package main

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"log"
	"net/http"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

type Config struct {
	AutoBind        bool `json:"auto_bind"`
	IntervalSeconds int  `json:"interval_seconds"`
	MaxEntries      int  `json:"max_entries"`
	LeaseTime       int  `json:"lease_time"`
}

type HostInfo struct {
	MacAddr  string `json:"mac"`
	IpAddr   string `json:"ip"`
	HostName string `json:"hostname"`
	PhyPort  string `json:"phy_port"`
	Bound    bool   `json:"bound"`
}

type StaticBinding struct {
	RowNo  int    `json:"row_no"`
	Alias  string `json:"alias"`
	Mac    string `json:"mac"`
	IP     string `json:"ip"`
	Enable string `json:"enable"`
}

type SyncResult struct {
	AddedCount int      `json:"added_count"`
	Added      []string `json:"added"`
	TotalBound int      `json:"total_bound"`
	Timestamp  string   `json:"timestamp"`
}

var (
	mu          sync.Mutex
	cfg         = Config{AutoBind: true, IntervalSeconds: 180, MaxEntries: 100, LeaseTime: 604800}
	dataDir     string
	pkgDir      string
	lanIP       = "192.168.5.1"
	lastSync    SyncResult
	reRow       = regexp.MustCompile(`(?s)<Row No="(\d+)">(.*?)</Row>`)
	reDM        = regexp.MustCompile(`<DM name="([^"]+)" val="([^"]*)"`)
	reCleanName = regexp.MustCompile(`[^A-Za-z0-9_-]`)
)

func envOr(key, def string) string {
	if v := strings.TrimSpace(os.Getenv(key)); v != "" {
		return v
	}
	return def
}

func loadConfig() {
	mu.Lock()
	defer mu.Unlock()
	p := filepath.Join(dataDir, "config.json")
	b, err := os.ReadFile(p)
	if err != nil {
		_ = saveConfigLocked()
		return
	}
	var c Config
	if err := json.Unmarshal(b, &c); err == nil {
		if c.IntervalSeconds < 15 {
			c.IntervalSeconds = 180
		}
		if c.MaxEntries < 1 || c.MaxEntries > 120 {
			c.MaxEntries = 100
		}
		if c.LeaseTime < 3600 {
			c.LeaseTime = 604800
		}
		cfg = c
	}
}

func saveConfigLocked() error {
	_ = os.MkdirAll(dataDir, 0700)
	b, err := json.MarshalIndent(cfg, "", "  ")
	if err != nil {
		return err
	}
	tmp := filepath.Join(dataDir, "config.json.tmp")
	if err := os.WriteFile(tmp, b, 0600); err != nil {
		return err
	}
	return os.Rename(tmp, filepath.Join(dataDir, "config.json"))
}

func runSendcmd(args ...string) (string, error) {
	ctx, cancel := context.WithTimeout(context.Background(), 8*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, "sendcmd", args...)
	var out bytes.Buffer
	cmd.Stdout = &out
	cmd.Stderr = &out
	err := cmd.Run()
	return out.String(), err
}

func parseRows(xmlStr string) []map[string]string {
	matches := reRow.FindAllStringSubmatch(xmlStr, -1)
	res := make([]map[string]string, 0, len(matches))
	for _, m := range matches {
		row := map[string]string{"_RowNo": m[1]}
		for _, dm := range reDM.FindAllStringSubmatch(m[2], -1) {
			row[dm[1]] = dm[2]
		}
		res = append(res, row)
	}
	return res
}

func getStaticBindings() ([]StaticBinding, error) {
	out, err := runSendcmd("1", "DB", "p", "DHCP4sStaticAddr")
	if err != nil && out == "" {
		return nil, err
	}
	rows := parseRows(out)
	list := make([]StaticBinding, 0, len(rows))
	for _, r := range rows {
		no, _ := strconv.Atoi(r["_RowNo"])
		list = append(list, StaticBinding{
			RowNo:  no,
			Alias:  r["Alias"],
			Mac:    strings.ToLower(r["Chaddr"]),
			IP:     r["Yiaddr"],
			Enable: r["Enable"],
		})
	}
	return list, nil
}

func getOnlineHosts(boundMacs map[string]bool) ([]HostInfo, error) {
	out, err := runSendcmd("1", "DB", "p", "DHCPSHostInfo")
	if err != nil && out == "" {
		return nil, err
	}
	rows := parseRows(out)
	list := make([]HostInfo, 0, len(rows))
	for _, r := range rows {
		mac := strings.ToLower(strings.TrimSpace(r["MacAddr"]))
		ip := strings.TrimSpace(r["IpAddr"])
		if mac == "" || ip == "" || mac == "00:00:00:00:00:00" || ip == "0.0.0.0" {
			continue
		}
		list = append(list, HostInfo{
			MacAddr:  mac,
			IpAddr:   ip,
			HostName: r["HostName"],
			PhyPort:  r["PhyPort"],
			Bound:    boundMacs[mac],
		})
	}
	return list, nil
}

func addStaticEntry(alias, mac, ip string) error {
	mac = strings.ToLower(strings.TrimSpace(mac))
	ip = strings.TrimSpace(ip)
	alias = reCleanName.ReplaceAllString(strings.TrimSpace(alias), "")
	bindings, err := getStaticBindings()
	if err != nil {
		return err
	}
	if len(bindings) >= 120 {
		return fmt.Errorf("静态绑定数量已达上限 (120)")
	}
	for _, b := range bindings {
		if b.Mac == mac {
			return fmt.Errorf("MAC %s 已绑定到 %s", mac, b.IP)
		}
		if b.IP == ip {
			return fmt.Errorf("IP %s 已被 %s 占用", ip, b.Mac)
		}
	}
	row := len(bindings)
	idx := row + 1
	if alias == "" {
		alias = fmt.Sprintf("Dev_%d", idx)
	}
	if _, err := runSendcmd("1", "DB", "addr", "DHCP4sStaticAddr"); err != nil {
		return err
	}
	rStr := strconv.Itoa(row)
	_, _ = runSendcmd("1", "DB", "set", "DHCP4sStaticAddr", rStr, "ViewName", fmt.Sprintf("DEV.V4DP.Sr.Pl1.Sa%d", idx))
	_, _ = runSendcmd("1", "DB", "set", "DHCP4sStaticAddr", rStr, "Enable", "1")
	_, _ = runSendcmd("1", "DB", "set", "DHCP4sStaticAddr", rStr, "Alias", alias)
	_, _ = runSendcmd("1", "DB", "set", "DHCP4sStaticAddr", rStr, "Chaddr", mac)
	_, _ = runSendcmd("1", "DB", "set", "DHCP4sStaticAddr", rStr, "Yiaddr", ip)
	_, _ = runSendcmd("1", "DB", "set", "DHCP4sStaticAddr", rStr, "IPRouters", lanIP)
	_, _ = runSendcmd("1", "DB", "set", "DHCP4sPool", "0", "StaticAddressNumberOfEntries", strconv.Itoa(idx))
	_, _ = runSendcmd("1", "DB", "save")
	return nil
}

func deleteStaticEntry(rowNo int) error {
	bindings, err := getStaticBindings()
	if err != nil {
		return err
	}
	if rowNo < 0 || rowNo >= len(bindings) {
		return fmt.Errorf("无效的行号 %d", rowNo)
	}
	if _, err := runSendcmd("1", "DB", "delr", "DHCP4sStaticAddr", strconv.Itoa(rowNo)); err != nil {
		return err
	}
	newCnt := len(bindings) - 1
	if newCnt < 0 {
		newCnt = 0
	}
	_, _ = runSendcmd("1", "DB", "set", "DHCP4sPool", "0", "StaticAddressNumberOfEntries", strconv.Itoa(newCnt))
	_, _ = runSendcmd("1", "DB", "save")
	return nil
}

func syncBindings(force bool) SyncResult {
	mu.Lock()
	enabled := cfg.AutoBind
	maxEntries := cfg.MaxEntries
	mu.Unlock()

	res := SyncResult{Timestamp: time.Now().Format("2006-01-02 15:04:05")}
	if !force && !enabled {
		return res
	}
	bindings, err := getStaticBindings()
	if err != nil {
		log.Printf("syncBindings: read static failed: %v", err)
		return res
	}
	existMac := make(map[string]bool)
	existIP := make(map[string]bool)
	for _, b := range bindings {
		existMac[b.Mac] = true
		existIP[b.IP] = true
	}
	hosts, err := getOnlineHosts(existMac)
	if err != nil {
		log.Printf("syncBindings: read hosts failed: %v", err)
		return res
	}
	total := len(bindings)
	changed := false
	for _, h := range hosts {
		if total >= maxEntries || total >= 120 {
			break
		}
		if existMac[h.MacAddr] || existIP[h.IpAddr] {
			continue
		}
		alias := reCleanName.ReplaceAllString(strings.TrimSpace(h.HostName), "")
		if alias == "" {
			alias = fmt.Sprintf("Dev_%d", total+1)
		}
		rowStr := strconv.Itoa(total)
		idx := total + 1
		if _, err := runSendcmd("1", "DB", "addr", "DHCP4sStaticAddr"); err != nil {
			continue
		}
		_, _ = runSendcmd("1", "DB", "set", "DHCP4sStaticAddr", rowStr, "ViewName", fmt.Sprintf("DEV.V4DP.Sr.Pl1.Sa%d", idx))
		_, _ = runSendcmd("1", "DB", "set", "DHCP4sStaticAddr", rowStr, "Enable", "1")
		_, _ = runSendcmd("1", "DB", "set", "DHCP4sStaticAddr", rowStr, "Alias", alias)
		_, _ = runSendcmd("1", "DB", "set", "DHCP4sStaticAddr", rowStr, "Chaddr", h.MacAddr)
		_, _ = runSendcmd("1", "DB", "set", "DHCP4sStaticAddr", rowStr, "Yiaddr", h.IpAddr)
		_, _ = runSendcmd("1", "DB", "set", "DHCP4sStaticAddr", rowStr, "IPRouters", lanIP)
		existMac[h.MacAddr] = true
		existIP[h.IpAddr] = true
		res.Added = append(res.Added, fmt.Sprintf("%s (%s -> %s)", alias, h.MacAddr, h.IpAddr))
		total++
		changed = true
	}
	if changed {
		_, _ = runSendcmd("1", "DB", "set", "DHCP4sPool", "0", "StaticAddressNumberOfEntries", strconv.Itoa(total))
		_, _ = runSendcmd("1", "DB", "save")
	}
	res.AddedCount = len(res.Added)
	res.TotalBound = total
	mu.Lock()
	lastSync = res
	mu.Unlock()
	return res
}

func writeJSON(w http.ResponseWriter, code int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(code)
	_ = json.NewEncoder(w).Encode(v)
}

func main() {
	port := envOr("RPKG_ADMIN_PORT", "19401")
	dataDir = envOr("RPKG_DATA_DIR", "/tmp/static-ip-guard-data")
	pkgDir = envOr("RPKG_PKG_DIR", ".")
	lanIP = envOr("RPKG_LAN_IP", "192.168.5.1")
	loadConfig()

	// Background auto-sync loop
	go func() {
		time.Sleep(5 * time.Second)
		syncBindings(false)
		for {
			mu.Lock()
			sec := cfg.IntervalSeconds
			mu.Unlock()
			if sec < 15 {
				sec = 180
			}
			time.Sleep(time.Duration(sec) * time.Second)
			syncBindings(false)
		}
	}()

	// SIGHUP reload
	sigCh := make(chan os.Signal, 1)
	signal.Notify(sigCh, syscall.SIGHUP)
	go func() {
		for range sigCh {
			loadConfig()
		}
	}()

	mux := http.NewServeMux()
	mux.HandleFunc("/health", func(w http.ResponseWriter, r *http.Request) {
		writeJSON(w, 200, map[string]any{"status": "ok", "plugin": "static-ip-guard"})
	})

	mux.HandleFunc("/api/status", func(w http.ResponseWriter, r *http.Request) {
		bindings, err1 := getStaticBindings()
		boundMacs := make(map[string]bool)
		for _, b := range bindings {
			boundMacs[b.Mac] = true
		}
		hosts, err2 := getOnlineHosts(boundMacs)
		mu.Lock()
		c := cfg
		ls := lastSync
		mu.Unlock()
		errMsg := ""
		if err1 != nil {
			errMsg = err1.Error()
		} else if err2 != nil {
			errMsg = err2.Error()
		}
		writeJSON(w, 200, map[string]any{
			"config":    c,
			"bindings":  bindings,
			"hosts":     hosts,
			"last_sync": ls,
			"error":     errMsg,
		})
	})

	mux.HandleFunc("/api/config", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			writeJSON(w, 405, map[string]string{"error": "method not allowed"})
			return
		}
		var req Config
		if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
			writeJSON(w, 400, map[string]string{"error": err.Error()})
			return
		}
		if req.IntervalSeconds < 15 {
			req.IntervalSeconds = 15
		}
		if req.MaxEntries < 1 || req.MaxEntries > 120 {
			req.MaxEntries = 100
		}
		if req.LeaseTime < 3600 {
			req.LeaseTime = 604800
		}
		mu.Lock()
		cfg = req
		err := saveConfigLocked()
		mu.Unlock()
		if err != nil {
			writeJSON(w, 500, map[string]string{"error": err.Error()})
			return
		}
		_, _ = runSendcmd("1", "DB", "set", "DHCP4sPool", "0", "LeaseTime", strconv.Itoa(req.LeaseTime))
		_, _ = runSendcmd("1", "DB", "save")
		writeJSON(w, 200, map[string]any{"ok": true, "config": req})
	})

	mux.HandleFunc("/api/sync", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			writeJSON(w, 405, map[string]string{"error": "method not allowed"})
			return
		}
		res := syncBindings(true)
		writeJSON(w, 200, map[string]any{"ok": true, "result": res})
	})

	mux.HandleFunc("/api/bind", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			writeJSON(w, 405, map[string]string{"error": "method not allowed"})
			return
		}
		var req struct {
			Alias string `json:"alias"`
			Mac   string `json:"mac"`
			IP    string `json:"ip"`
		}
		if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
			writeJSON(w, 400, map[string]string{"error": err.Error()})
			return
		}
		if err := addStaticEntry(req.Alias, req.Mac, req.IP); err != nil {
			writeJSON(w, 400, map[string]string{"error": err.Error()})
			return
		}
		writeJSON(w, 200, map[string]any{"ok": true})
	})

	mux.HandleFunc("/api/delete", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			writeJSON(w, 405, map[string]string{"error": "method not allowed"})
			return
		}
		var req struct {
			RowNo int `json:"row_no"`
		}
		if err := json.NewDecoder(r.Body).Decode(&req); err != nil {
			writeJSON(w, 400, map[string]string{"error": err.Error()})
			return
		}
		if err := deleteStaticEntry(req.RowNo); err != nil {
			writeJSON(w, 400, map[string]string{"error": err.Error()})
			return
		}
		writeJSON(w, 200, map[string]any{"ok": true})
	})

	assetsDir := filepath.Join(pkgDir, "assets")
	fs := http.FileServer(http.Dir(assetsDir))
	mux.Handle("/", fs)

	addr := "127.0.0.1:" + port
	log.Printf("static-ip-guard listening on %s (pkg=%s data=%s)", addr, pkgDir, dataDir)
	log.Fatal(http.ListenAndServe(addr, mux))
}
