#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int auto_bind;
    int interval_seconds;
    int max_entries;
    int lease_time;
} Config;

typedef struct {
    int row_no;
    char alias[64];
    char mac[32];
    char ip[32];
    char enable[8];
} Binding;

typedef struct {
    char mac[32];
    char ip[32];
    char hostname[64];
    char phy_port[32];
    int bound;
} HostInfo;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static Config g_cfg = {1, 180, 100, 604800};
static char g_data_dir[256] = "/tmp/static-ip-guard-data";
static char g_pkg_dir[256] = ".";
static char g_lan_ip[64] = "192.168.5.1";
static int g_last_added = 0;
static int g_last_total = 0;
static char g_last_ts[32] = "";

static const char *env_or(const char *k, const char *def) {
    const char *v = getenv(k);
    return (v && v[0]) ? v : def;
}

static void json_escape(const char *in, char *out, size_t outsz) {
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 2 < outsz; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') {
            out[j++] = '\\';
            out[j++] = (char)c;
        } else if (c >= 0x20) {
            out[j++] = (char)c;
        }
    }
    out[j] = '\0';
}

static void clean_alias(const char *in, char *out, size_t outsz) {
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 1 < outsz; i++) {
        unsigned char c = (unsigned char)in[i];
        if (isalnum(c) || c == '_' || c == '-') out[j++] = (char)c;
    }
    out[j] = '\0';
}

static void to_lower_str(char *s) {
    for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

static bool is_valid_mac(const char *s) {
    if (!s || strlen(s) != 17) return false;
    for (int i = 0; i < 17; i++) {
        if ((i % 3) == 2) {
            if (s[i] != ':') return false;
        } else if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

static bool is_valid_ip(const char *s) {
    struct in_addr a;
    return s && inet_pton(AF_INET, s, &a) == 1;
}

static void save_config_locked(void) {
    mkdir(g_data_dir, 0700);
    char path[320], tmp[336];
    snprintf(path, sizeof(path), "%s/config.json", g_data_dir);
    snprintf(tmp, sizeof(tmp), "%s/config.json.tmp", g_data_dir);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "{\"auto_bind\":%s,\"interval_seconds\":%d,\"max_entries\":%d,\"lease_time\":%d}\n",
            g_cfg.auto_bind ? "true" : "false", g_cfg.interval_seconds, g_cfg.max_entries, g_cfg.lease_time);
    fclose(f);
    chmod(tmp, 0600);
    rename(tmp, path);
}

static int parse_json_int(const char *buf, const char *key, int def) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(buf, pat);
    if (!p) return def;
    p = strchr(p + strlen(pat), ':');
    if (!p) return def;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (strncmp(p, "true", 4) == 0) return 1;
    if (strncmp(p, "false", 5) == 0) return 0;
    return atoi(p);
}

static bool parse_json_str(const char *buf, const char *key, char *out, size_t outsz) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(buf, pat);
    if (!p) return false;
    p = strchr(p + strlen(pat), ':');
    if (!p) return false;
    p = strchr(p, '"');
    if (!p) return false;
    p++;
    size_t j = 0;
    while (*p && *p != '"' && j + 1 < outsz) {
        if (*p == '\\' && p[1]) p++;
        out[j++] = *p++;
    }
    out[j] = '\0';
    return true;
}

static void load_config(void) {
    pthread_mutex_lock(&g_mu);
    char path[320];
    snprintf(path, sizeof(path), "%s/config.json", g_data_dir);
    FILE *f = fopen(path, "r");
    if (!f) {
        save_config_locked();
        pthread_mutex_unlock(&g_mu);
        return;
    }
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    buf[n] = '\0';
    fclose(f);
    g_cfg.auto_bind = parse_json_int(buf, "auto_bind", 1) ? 1 : 0;
    g_cfg.interval_seconds = parse_json_int(buf, "interval_seconds", 180);
    g_cfg.max_entries = parse_json_int(buf, "max_entries", 100);
    g_cfg.lease_time = parse_json_int(buf, "lease_time", 604800);
    if (g_cfg.interval_seconds < 15) g_cfg.interval_seconds = 180;
    if (g_cfg.max_entries < 1 || g_cfg.max_entries > 120) g_cfg.max_entries = 100;
    if (g_cfg.lease_time < 3600) g_cfg.lease_time = 604800;
    pthread_mutex_unlock(&g_mu);
}

static int run_cmd(const char *cmd, char *out, size_t outsz) {
    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;
    size_t total = 0;
    if (out && outsz > 1) {
        while (total + 1 < outsz) {
            size_t n = fread(out + total, 1, outsz - 1 - total, fp);
            if (n == 0) break;
            total += n;
        }
        out[total] = '\0';
    } else {
        char tmp[256];
        while (fread(tmp, 1, sizeof(tmp), fp) > 0) {}
    }
    return pclose(fp);
}

static bool extract_dm(const char *line, const char *name, char *val, size_t valsz) {
    char pat[64];
    snprintf(pat, sizeof(pat), "name=\"%s\" val=\"", name);
    const char *p = strstr(line, pat);
    if (!p) return false;
    p += strlen(pat);
    size_t j = 0;
    while (*p && *p != '"' && j + 1 < valsz) val[j++] = *p++;
    val[j] = '\0';
    return true;
}

static int read_bindings(Binding *arr, int maxn) {
    char *buf = malloc(65536);
    if (!buf) return 0;
    buf[0] = '\0';
    run_cmd("sendcmd 1 DB p DHCP4sStaticAddr 2>/dev/null", buf, 65536);
    int cnt = 0;
    Binding cur;
    memset(&cur, 0, sizeof(cur));
    bool in_row = false;
    char *saveptr = NULL;
    for (char *ln = strtok_r(buf, "\n", &saveptr); ln; ln = strtok_r(NULL, "\n", &saveptr)) {
        const char *rp = strstr(ln, "<Row No=\"");
        if (rp) {
            memset(&cur, 0, sizeof(cur));
            cur.row_no = atoi(rp + 9);
            in_row = true;
        } else if (in_row && strstr(ln, "</Row>")) {
            if (cnt < maxn && cur.mac[0]) arr[cnt++] = cur;
            in_row = false;
        } else if (in_row) {
            extract_dm(ln, "Alias", cur.alias, sizeof(cur.alias));
            if (extract_dm(ln, "Chaddr", cur.mac, sizeof(cur.mac))) to_lower_str(cur.mac);
            extract_dm(ln, "Yiaddr", cur.ip, sizeof(cur.ip));
            extract_dm(ln, "Enable", cur.enable, sizeof(cur.enable));
        }
    }
    free(buf);
    return cnt;
}

static int read_hosts(HostInfo *arr, int maxn, Binding *binds, int bcnt) {
    char *buf = malloc(65536);
    if (!buf) return 0;
    buf[0] = '\0';
    run_cmd("sendcmd 1 DB p DHCPSHostInfo 2>/dev/null", buf, 65536);
    int cnt = 0;
    HostInfo cur;
    memset(&cur, 0, sizeof(cur));
    bool in_row = false;
    char *saveptr = NULL;
    for (char *ln = strtok_r(buf, "\n", &saveptr); ln; ln = strtok_r(NULL, "\n", &saveptr)) {
        if (strstr(ln, "<Row No=\"")) {
            memset(&cur, 0, sizeof(cur));
            in_row = true;
        } else if (in_row && strstr(ln, "</Row>")) {
            if (cnt < maxn && is_valid_mac(cur.mac) && is_valid_ip(cur.ip) &&
                strcmp(cur.mac, "00:00:00:00:00:00") != 0 && strcmp(cur.ip, "0.0.0.0") != 0) {
                cur.bound = 0;
                for (int i = 0; i < bcnt; i++) {
                    if (strcmp(binds[i].mac, cur.mac) == 0) { cur.bound = 1; break; }
                }
                arr[cnt++] = cur;
            }
            in_row = false;
        } else if (in_row) {
            if (extract_dm(ln, "MacAddr", cur.mac, sizeof(cur.mac))) to_lower_str(cur.mac);
            extract_dm(ln, "IpAddr", cur.ip, sizeof(cur.ip));
            extract_dm(ln, "HostName", cur.hostname, sizeof(cur.hostname));
            extract_dm(ln, "PhyPort", cur.phy_port, sizeof(cur.phy_port));
        }
    }
    free(buf);
    return cnt;
}

static int add_binding_raw(int row, const char *alias_in, const char *mac, const char *ip) {
    char alias[64];
    clean_alias(alias_in, alias, sizeof(alias));
    if (!alias[0]) snprintf(alias, sizeof(alias), "Dev_%d", row + 1);
    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "sendcmd 1 DB addr DHCP4sStaticAddr >/dev/null 2>&1 && "
             "sendcmd 1 DB set DHCP4sStaticAddr %d ViewName DEV.V4DP.Sr.Pl1.Sa%d >/dev/null 2>&1 && "
             "sendcmd 1 DB set DHCP4sStaticAddr %d Enable 1 >/dev/null 2>&1 && "
             "sendcmd 1 DB set DHCP4sStaticAddr %d Alias '%s' >/dev/null 2>&1 && "
             "sendcmd 1 DB set DHCP4sStaticAddr %d Chaddr '%s' >/dev/null 2>&1 && "
             "sendcmd 1 DB set DHCP4sStaticAddr %d Yiaddr '%s' >/dev/null 2>&1 && "
             "sendcmd 1 DB set DHCP4sStaticAddr %d IPRouters '%s' >/dev/null 2>&1",
             row, row + 1, row, row, alias, row, mac, row, ip, row, g_lan_ip);
    return run_cmd(cmd, NULL, 0);
}

static void save_db_count(int cnt) {
    char cmd[192];
    snprintf(cmd, sizeof(cmd),
             "sendcmd 1 DB set DHCP4sPool 0 StaticAddressNumberOfEntries %d >/dev/null 2>&1; "
             "sendcmd 1 DB save >/dev/null 2>&1", cnt);
    run_cmd(cmd, NULL, 0);
}

static int do_sync(bool force, int *out_total) {
    pthread_mutex_lock(&g_mu);
    int enabled = g_cfg.auto_bind;
    int max_e = g_cfg.max_entries;
    pthread_mutex_unlock(&g_mu);
    if (!force && !enabled) return 0;

    Binding binds[128];
    HostInfo hosts[128];
    int bcnt = read_bindings(binds, 128);
    int hcnt = read_hosts(hosts, 128, binds, bcnt);
    int added = 0;
    for (int i = 0; i < hcnt && bcnt < max_e && bcnt < 120; i++) {
        bool dup = false;
        for (int j = 0; j < bcnt; j++) {
            if (strcmp(binds[j].mac, hosts[i].mac) == 0 || strcmp(binds[j].ip, hosts[i].ip) == 0) {
                dup = true; break;
            }
        }
        if (dup) continue;
        if (add_binding_raw(bcnt, hosts[i].hostname, hosts[i].mac, hosts[i].ip) == 0) {
            snprintf(binds[bcnt].mac, sizeof(binds[bcnt].mac), "%s", hosts[i].mac);
            snprintf(binds[bcnt].ip, sizeof(binds[bcnt].ip), "%s", hosts[i].ip);
            bcnt++;
            added++;
        }
    }
    if (added > 0) save_db_count(bcnt);

    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    pthread_mutex_lock(&g_mu);
    g_last_added = added;
    g_last_total = bcnt;
    strftime(g_last_ts, sizeof(g_last_ts), "%Y-%m-%d %H:%M:%S", &tmv);
    pthread_mutex_unlock(&g_mu);
    if (out_total) *out_total = bcnt;
    return added;
}

static void *bg_loop(void *arg) {
    (void)arg;
    sleep(5);
    do_sync(false, NULL);
    for (;;) {
        pthread_mutex_lock(&g_mu);
        int sec = g_cfg.interval_seconds;
        pthread_mutex_unlock(&g_mu);
        if (sec < 15) sec = 180;
        sleep((unsigned int)sec);
        do_sync(false, NULL);
    }
    return NULL;
}

static void send_resp(int fd, int code, const char *ct, const char *body, size_t blen) {
    char hdr[256];
    const char *msg = (code == 200) ? "OK" : (code == 400 ? "Bad Request" : (code == 404 ? "Not Found" : "Error"));
    int hlen = snprintf(hdr, sizeof(hdr),
                        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                        code, msg, ct, blen);
    (void)write(fd, hdr, (size_t)hlen);
    if (body && blen > 0) (void)write(fd, body, blen);
}

static void send_json(int fd, int code, const char *json) {
    send_resp(fd, code, "application/json; charset=utf-8", json, strlen(json));
}

static void serve_asset(int fd, const char *rel) {
    if (strstr(rel, "..")) { send_json(fd, 400, "{\"error\":\"bad path\"}"); return; }
    char path[384];
    if (!rel[0] || strcmp(rel, "/") == 0) snprintf(path, sizeof(path), "%s/assets/index.html", g_pkg_dir);
    else snprintf(path, sizeof(path), "%s/assets/%s", g_pkg_dir, rel[0] == '/' ? rel + 1 : rel);
    FILE *f = fopen(path, "rb");
    if (!f) { send_json(fd, 404, "{\"error\":\"not found\"}"); return; }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || sz > 262144) { fclose(f); send_json(fd, 500, "{\"error\":\"too large\"}"); return; }
    char *buf = malloc((size_t)sz + 1);
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    const char *ct = "application/octet-stream";
    if (strstr(path, ".html")) ct = "text/html; charset=utf-8";
    else if (strstr(path, ".css")) ct = "text/css; charset=utf-8";
    else if (strstr(path, ".js")) ct = "application/javascript; charset=utf-8";
    else if (strstr(path, ".svg")) ct = "image/svg+xml";
    send_resp(fd, 200, ct, buf, n);
    free(buf);
}

static void handle_client(int fd) {
    char req[8192];
    ssize_t n = read(fd, req, sizeof(req) - 1);
    if (n <= 0) { close(fd); return; }
    req[n] = '\0';
    char method[16] = "", path[256] = "";
    sscanf(req, "%15s %255s", method, path);
    char *q = strchr(path, '?');
    if (q) *q = '\0';
    const char *body = strstr(req, "\r\n\r\n");
    body = body ? (body + 4) : "";

    if (strcmp(path, "/health") == 0) {
        send_json(fd, 200, "{\"status\":\"ok\",\"plugin\":\"static-ip-guard\"}");
    } else if (strcmp(path, "/api/status") == 0) {
        Binding binds[128];
        HostInfo hosts[128];
        int bcnt = read_bindings(binds, 128);
        int hcnt = read_hosts(hosts, 128, binds, bcnt);
        pthread_mutex_lock(&g_mu);
        Config c = g_cfg;
        char lts[32]; snprintf(lts, sizeof(lts), "%s", g_last_ts);
        int ladd = g_last_added, ltot = g_last_total;
        pthread_mutex_unlock(&g_mu);

        char *out = malloc(65536);
        size_t pos = 0;
        pos += (size_t)snprintf(out + pos, 65536 - pos,
            "{\"config\":{\"auto_bind\":%s,\"interval_seconds\":%d,\"max_entries\":%d,\"lease_time\":%d},"
            "\"last_sync\":{\"added_count\":%d,\"total_bound\":%d,\"timestamp\":\"%s\"},\"bindings\":[",
            c.auto_bind ? "true" : "false", c.interval_seconds, c.max_entries, c.lease_time, ladd, ltot, lts);
        for (int i = 0; i < bcnt && pos < 60000; i++) {
            char ea[128]; json_escape(binds[i].alias, ea, sizeof(ea));
            pos += (size_t)snprintf(out + pos, 65536 - pos, "%s{\"row_no\":%d,\"alias\":\"%s\",\"mac\":\"%s\",\"ip\":\"%s\"}",
                i ? "," : "", binds[i].row_no, ea, binds[i].mac, binds[i].ip);
        }
        pos += (size_t)snprintf(out + pos, 65536 - pos, "],\"hosts\":[");
        for (int i = 0; i < hcnt && pos < 64000; i++) {
            char eh[128]; json_escape(hosts[i].hostname, eh, sizeof(eh));
            pos += (size_t)snprintf(out + pos, 65536 - pos, "%s{\"hostname\":\"%s\",\"ip\":\"%s\",\"mac\":\"%s\",\"phy_port\":\"%s\",\"bound\":%s}",
                i ? "," : "", eh, hosts[i].ip, hosts[i].mac, hosts[i].phy_port, hosts[i].bound ? "true" : "false");
        }
        pos += (size_t)snprintf(out + pos, 65536 - pos, "]}");
        send_resp(fd, 200, "application/json; charset=utf-8", out, pos);
        free(out);
    } else if (strcmp(path, "/api/config") == 0 && strcmp(method, "POST") == 0) {
        pthread_mutex_lock(&g_mu);
        g_cfg.auto_bind = parse_json_int(body, "auto_bind", g_cfg.auto_bind) ? 1 : 0;
        g_cfg.interval_seconds = parse_json_int(body, "interval_seconds", g_cfg.interval_seconds);
        g_cfg.max_entries = parse_json_int(body, "max_entries", g_cfg.max_entries);
        g_cfg.lease_time = parse_json_int(body, "lease_time", g_cfg.lease_time);
        if (g_cfg.interval_seconds < 15) g_cfg.interval_seconds = 15;
        if (g_cfg.max_entries < 1 || g_cfg.max_entries > 120) g_cfg.max_entries = 100;
        if (g_cfg.lease_time < 3600) g_cfg.lease_time = 604800;
        int lt = g_cfg.lease_time;
        save_config_locked();
        pthread_mutex_unlock(&g_mu);
        char cmd[192];
        snprintf(cmd, sizeof(cmd), "sendcmd 1 DB set DHCP4sPool 0 LeaseTime %d >/dev/null 2>&1; sendcmd 1 DB save >/dev/null 2>&1", lt);
        run_cmd(cmd, NULL, 0);
        send_json(fd, 200, "{\"ok\":true}");
    } else if (strcmp(path, "/api/sync") == 0 && strcmp(method, "POST") == 0) {
        int tot = 0;
        int add = do_sync(true, &tot);
        char resp[160];
        snprintf(resp, sizeof(resp), "{\"ok\":true,\"result\":{\"added_count\":%d,\"total_bound\":%d}}", add, tot);
        send_json(fd, 200, resp);
    } else if (strcmp(path, "/api/bind") == 0 && strcmp(method, "POST") == 0) {
        char alias[64] = "", mac[32] = "", ip[32] = "";
        parse_json_str(body, "alias", alias, sizeof(alias));
        parse_json_str(body, "mac", mac, sizeof(mac));
        parse_json_str(body, "ip", ip, sizeof(ip));
        to_lower_str(mac);
        if (!is_valid_mac(mac) || !is_valid_ip(ip)) {
            send_json(fd, 400, "{\"error\":\"MAC 或 IP 格式不正确\"}");
        } else {
            Binding binds[128];
            int bcnt = read_bindings(binds, 128);
            bool dup = false;
            for (int i = 0; i < bcnt; i++) {
                if (strcmp(binds[i].mac, mac) == 0 || strcmp(binds[i].ip, ip) == 0) dup = true;
            }
            if (dup) send_json(fd, 400, "{\"error\":\"该 MAC 或 IP 已存在静态绑定\"}");
            else if (bcnt >= 120) send_json(fd, 400, "{\"error\":\"静态绑定已达上限\"}");
            else {
                add_binding_raw(bcnt, alias, mac, ip);
                save_db_count(bcnt + 1);
                send_json(fd, 200, "{\"ok\":true}");
            }
        }
    } else if (strcmp(path, "/api/delete") == 0 && strcmp(method, "POST") == 0) {
        int row = parse_json_int(body, "row_no", -1);
        Binding binds[128];
        int bcnt = read_bindings(binds, 128);
        if (row < 0 || row >= bcnt) {
            send_json(fd, 400, "{\"error\":\"无效行号\"}");
        } else {
            char cmd[128];
            snprintf(cmd, sizeof(cmd), "sendcmd 1 DB delr DHCP4sStaticAddr %d >/dev/null 2>&1", row);
            run_cmd(cmd, NULL, 0);
            save_db_count(bcnt - 1);
            send_json(fd, 200, "{\"ok\":true}");
        }
    } else {
        serve_asset(fd, path);
    }
    close(fd);
}

static void on_sighup(int sig) { (void)sig; load_config(); }

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, on_sighup);
    int port = atoi(env_or("RPKG_ADMIN_PORT", "19401"));
    snprintf(g_data_dir, sizeof(g_data_dir), "%s", env_or("RPKG_DATA_DIR", "/tmp/static-ip-guard-data"));
    snprintf(g_pkg_dir, sizeof(g_pkg_dir), "%s", env_or("RPKG_PKG_DIR", "."));
    snprintf(g_lan_ip, sizeof(g_lan_ip), "%s", env_or("RPKG_LAN_IP", "192.168.5.1"));
    load_config();

    pthread_t th;
    pthread_create(&th, NULL, bg_loop, NULL);
    pthread_detach(th);

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(srv, 16) != 0) {
        perror("bind/listen");
        return 1;
    }
    for (;;) {
        int cfd = accept(srv, NULL, NULL);
        if (cfd >= 0) handle_client(cfd);
    }
    return 0;
}
