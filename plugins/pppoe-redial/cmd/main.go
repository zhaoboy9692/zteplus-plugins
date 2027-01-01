package main

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"syscall"
	"time"
)

type Config struct {
	ScheduleEnabled bool   `json:"schedule_enabled"`
	ScheduleMode    string `json:"schedule_mode"` // "daily" or "interval"
	DailyTime       string `json:"daily_time"`    // "HH:MM", e.g. "04:00"
	IntervalHours   int    `json:"interval_hours"`
	WaitSeconds     int    `json:"wait_seconds"` // delay between disconnect and redial
	ProbePublicIP   bool   `json:"probe_public_ip"`
}

type RedialRecord struct {
	Timestamp string `json:"timestamp"`
	Trigger   string `json:"trigger"` // "manual" or "schedule"
	OldPPP    string `json:"old_ppp"`
	NewPPP    string `json:"new_ppp"`
	OldPublic string `json:"old_public"`
	NewPublic string `json:"new_public"`
	Success   bool   `json:"success"`
	Message   string `json:"message"`
}

var (
	mu         sync.Mutex
	redialing  bool
	cfg        = Config{ScheduleEnabled: false, ScheduleMode: "daily", DailyTime: "04:00", IntervalHours: 12, WaitSeconds: 5, ProbePublicIP: true}
	history    []RedialRecord
	dataDir    string
	pkgDir     string
	lastRunDay string
	lastRunAt  time.Time
	reInetAddr = regexp.MustCompile(`inet addr:([0-9]+\.[0-9]+\.[0-9]+\.[0-9]+)`)
	reIPAddr   = regexp.MustCompile(`inet ([0-9]+\.[0-9]+\.[0-9]+\.[0-9]+)`)
)

func envOr(key, def string) string {
	if v := strings.TrimSpace(os.Getenv(key)); v != "" {
		return v
	}
	return def
}

func loadState() {
	mu.Lock()
	defer mu.Unlock()
	if b, err := os.ReadFile(filepath.Join(dataDir, "config.json")); err == nil {
		var c Config
		if json.Unmarshal(b, &c) == nil {
			if c.ScheduleMode != "daily" && c.ScheduleMode != "interval" {
				c.ScheduleMode = "daily"
			}
			if c.DailyTime == "" {
				c.DailyTime = "04:00"
			}
			if c.IntervalHours < 1 {
				c.IntervalHours = 12
			}
			if c.WaitSeconds < 0 || c.WaitSeconds > 60 {
				c.WaitSeconds = 5
			}
			cfg = c
		}
	} else {
		_ = saveConfigLocked()
	}
	if b, err := os.ReadFile(filepath.Join(dataDir, "history.json")); err == nil {
		_ = json.Unmarshal(b, &history)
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

func saveHistoryLocked() {
	_ = os.MkdirAll(dataDir, 0700)
	if len(history) > 30 {
		history = history[:30]
	}
	b, err := json.MarshalIndent(history, "", "  ")
	if err != nil {
		return
	}
	tmp := filepath.Join(dataDir, "history.json.tmp")
	if os.WriteFile(tmp, b, 0600) == nil {
		_ = os.Rename(tmp, filepath.Join(dataDir, "history.json"))
	}
}

func getPPPIP() string {
	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()
	out, err := exec.CommandContext(ctx, "ifconfig", "ppp0").CombinedOutput()
	if err == nil {
		if m := reInetAddr.FindStringSubmatch(string(out)); len(m) > 1 {
			return m[1]
		}
	}
	out2, err2 := exec.CommandContext(ctx, "ip", "-4", "addr", "show", "dev", "ppp0").CombinedOutput()
	if err2 == nil {
		if m := reIPAddr.FindStringSubmatch(string(out2)); len(m) > 1 {
			return m[1]
		}
	}
	return ""
}

func getPublicIP() string {
	client := &http.Client{Timeout: 4 * time.Second}
	urls := []string{"http://ip.3322.net", "http://myip.ipip.net/s", "http://ifconfig.me/ip"}
	for _, u := range urls {
		resp, err := client.Get(u)
		if err != nil {
			continue
		}
		b, _ := io.ReadAll(io.LimitReader(resp.Body, 128))
		resp.Body.Close()
		s := strings.TrimSpace(string(b))
		if len(s) >= 7 && len(s) <= 45 && !strings.Contains(s, "<") {
			return s
		}
	}
	return ""
}

func doRedial(trigger string, waitSec int) RedialRecord {
	mu.Lock()
	if redialing {
		mu.Unlock()
		return RedialRecord{
			Timestamp: time.Now().Format("2006-01-02 15:04:05"),
			Trigger:   trigger,
			Success:   false,
			Message:   "已有重拨任务正在执行中，请稍候",
		}
	}
	redialing = true
	probe := cfg.ProbePublicIP
	mu.Unlock()

	defer func() {
		mu.Lock()
		redialing = false
		mu.Unlock()
	}()

	rec := RedialRecord{
		Timestamp: time.Now().Format("2006-01-02 15:04:05"),
		Trigger:   trigger,
		OldPPP:    getPPPIP(),
	}
	if probe {
		rec.OldPublic = getPublicIP()
	}

	// Send SIGHUP to pppd to trigger clean redial
	var out bytes.Buffer
	cmd := exec.Command("killall", "-HUP", "pppd")
	cmd.Stdout = &out
	cmd.Stderr = &out
	if err := cmd.Run(); err != nil {
		rec.Success = false
		rec.Message = fmt.Sprintf("触发重拨失败: %v (%s)", err, strings.TrimSpace(out.String()))
	} else {
		if waitSec < 3 {
			waitSec = 3
		}
		time.Sleep(time.Duration(waitSec) * time.Second)
		// Poll up to 20s for new ppp0 IP
		deadline := time.Now().Add(20 * time.Second)
		for time.Now().Before(deadline) {
			ip := getPPPIP()
			if ip != "" {
				rec.NewPPP = ip
				break
			}
			time.Sleep(1 * time.Second)
		}
		if probe && rec.NewPPP != "" {
			time.Sleep(1 * time.Second)
			rec.NewPublic = getPublicIP()
		}
		if rec.NewPPP != "" {
			rec.Success = true
			if rec.OldPPP != rec.NewPPP || (rec.OldPublic != "" && rec.NewPublic != "" && rec.OldPublic != rec.NewPublic) {
				rec.Message = "重拨成功，IP 已更新"
			} else {
				rec.Message = "重拨成功（运营商复用原 IP，可适当调大等待秒数）"
			}
		} else {
			rec.Success = false
			rec.Message = "已触发重拨，但 20 秒内未检测到 ppp0 新地址"
		}
	}

	mu.Lock()
	history = append([]RedialRecord{rec}, history...)
	saveHistoryLocked()
	lastRunAt = time.Now()
	mu.Unlock()
	return rec
}

func schedulerLoop() {
	lastRunAt = time.Now()
	ticker := time.NewTicker(20 * time.Second)
	defer ticker.Stop()
	for now := range ticker.C {
		mu.Lock()
		c := cfg
		busy := redialing
		lDay := lastRunDay
		lAt := lastRunAt
		mu.Unlock()

		if !c.ScheduleEnabled || busy {
			continue
		}
		if c.ScheduleMode == "daily" {
			today := now.Format("2006-01-02")
			hhmm := now.Format("15:04")
			if hhmm == c.DailyTime && lDay != today {
				mu.Lock()
				lastRunDay = today
				mu.Unlock()
				go doRedial("schedule", c.WaitSeconds)
			}
		} else if c.ScheduleMode == "interval" {
			dur := time.Duration(c.IntervalHours) * time.Hour
			if dur >= time.Hour && now.Sub(lAt) >= dur {
				go doRedial("schedule", c.WaitSeconds)
			}
		}
	}
}

func writeJSON(w http.ResponseWriter, code int, v any) {
	w.Header().Set("Content-Type", "application/json; charset=utf-8")
	w.WriteHeader(code)
	_ = json.NewEncoder(w).Encode(v)
}

func main() {
	port := envOr("RPKG_ADMIN_PORT", "19402")
	dataDir = envOr("RPKG_DATA_DIR", "/tmp/pppoe-redial-data")
	pkgDir = envOr("RPKG_PKG_DIR", ".")
	loadState()

	go schedulerLoop()

	sigCh := make(chan os.Signal, 1)
	signal.Notify(sigCh, syscall.SIGHUP)
	go func() {
		for range sigCh {
			loadState()
		}
	}()

	mux := http.NewServeMux()
	mux.HandleFunc("/health", func(w http.ResponseWriter, r *http.Request) {
		writeJSON(w, 200, map[string]any{"status": "ok", "plugin": "pppoe-redial"})
	})

	mux.HandleFunc("/api/status", func(w http.ResponseWriter, r *http.Request) {
		pppIP := getPPPIP()
		pubIP := ""
		if r.URL.Query().Get("probe") == "1" {
			pubIP = getPublicIP()
		}
		mu.Lock()
		c := cfg
		h := make([]RedialRecord, len(history))
		copy(h, history)
		busy := redialing
		mu.Unlock()
		writeJSON(w, 200, map[string]any{
			"ppp_ip":     pppIP,
			"public_ip":  pubIP,
			"redialing":  busy,
			"router_now": time.Now().Format("2006-01-02 15:04:05"),
			"config":     c,
			"history":    h,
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
		if req.ScheduleMode != "daily" && req.ScheduleMode != "interval" {
			req.ScheduleMode = "daily"
		}
		if req.IntervalHours < 1 {
			req.IntervalHours = 1
		}
		if req.WaitSeconds < 0 {
			req.WaitSeconds = 0
		}
		if req.WaitSeconds > 60 {
			req.WaitSeconds = 60
		}
		mu.Lock()
		cfg = req
		err := saveConfigLocked()
		mu.Unlock()
		if err != nil {
			writeJSON(w, 500, map[string]string{"error": err.Error()})
			return
		}
		writeJSON(w, 200, map[string]any{"ok": true, "config": req})
	})

	mux.HandleFunc("/api/redial", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			writeJSON(w, 405, map[string]string{"error": "method not allowed"})
			return
		}
		var req struct {
			WaitSeconds int `json:"wait_seconds"`
		}
		_ = json.NewDecoder(r.Body).Decode(&req)
		mu.Lock()
		wait := cfg.WaitSeconds
		mu.Unlock()
		if req.WaitSeconds > 0 && req.WaitSeconds <= 60 {
			wait = req.WaitSeconds
		}
		rec := doRedial("manual", wait)
		writeJSON(w, 200, map[string]any{"ok": rec.Success, "record": rec})
	})

	mux.HandleFunc("/api/clear-history", func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodPost {
			writeJSON(w, 405, map[string]string{"error": "method not allowed"})
			return
		}
		mu.Lock()
		history = nil
		saveHistoryLocked()
		mu.Unlock()
		writeJSON(w, 200, map[string]any{"ok": true})
	})

	assetsDir := filepath.Join(pkgDir, "assets")
	mux.Handle("/", http.FileServer(http.Dir(assetsDir)))

	addr := "127.0.0.1:" + port
	log.Printf("pppoe-redial listening on %s (pkg=%s data=%s)", addr, pkgDir, dataDir)
	log.Fatal(http.ListenAndServe(addr, mux))
}
