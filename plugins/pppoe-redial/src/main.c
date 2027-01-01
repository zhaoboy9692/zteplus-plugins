#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    int schedule_enabled;
    char schedule_mode[16]; // "daily" or "interval"
    char daily_time[8];     // "04:00"
    int interval_hours;
    int wait_seconds;
    int probe_public_ip;
} Config;

typedef struct {
    char timestamp[32];
    char trigger[16];
    char old_ppp[32];
    char new_ppp[32];
    char old_public[48];
    char new_public[48];
    int success;
    char message[128];
} Record;

#define MAX_HIST 25

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static Config g_cfg = {0, "daily", "04:00", 12, 5, 1};
static Record g_hist[MAX_HIST];
static int g_hcnt = 0;
static int g_redialing = 0;
static char g_data_dir[256] = "/tmp/pppoe-redial-data";
static char g_pkg_dir[256] = ".";
static char g_last_day[16] = "";
static time_t g_last_run = 0;

static const char *env_or(const char *k, const char *def) {
    const char *v = getenv(k);
    return (v && v[0]) ? v : def;
}

static void json_escape(const char *in, char *out, size_t outsz) {
    size_t j = 0;
    for (size_t i = 0; in && in[i] && j + 2 < outsz; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') { out[j++] = '\\'; out[j++] = (char)c; }
        else if (c >= 0x20) out[j++] = (char)c;
    }
    out[j] = '\0';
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

static void save_config_locked(void) {
    mkdir(g_data_dir, 0700);
    char path[320], tmp[336];
    snprintf(path, sizeof(path), "%s/config.json", g_data_dir);
    snprintf(tmp, sizeof(tmp), "%s/config.json.tmp", g_data_dir);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "{\"schedule_enabled\":%s,\"schedule_mode\":\"%s\",\"daily_time\":\"%s\",\"interval_hours\":%d,\"wait_seconds\":%d,\"probe_public_ip\":%s}\n",
            g_cfg.schedule_enabled ? "true" : "false", g_cfg.schedule_mode, g_cfg.daily_time,
            g_cfg.interval_hours, g_cfg.wait_seconds, g_cfg.probe_public_ip ? "true" : "false");
    fclose(f);
    chmod(tmp, 0600);
    rename(tmp, path);
}

static void save_history_locked(void) {
    mkdir(g_data_dir, 0700);
    char path[320], tmp[336];
    snprintf(path, sizeof(path), "%s/history.tsv", g_data_dir);
    snprintf(tmp, sizeof(tmp), "%s/history.tsv.tmp", g_data_dir);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    for (int i = 0; i < g_hcnt; i++) {
        fprintf(f, "%s\t%s\t%s\t%s\t%s\t%s\t%d\t%s\n",
                g_hist[i].timestamp, g_hist[i].trigger, g_hist[i].old_ppp, g_hist[i].new_ppp,
                g_hist[i].old_public, g_hist[i].new_public, g_hist[i].success, g_hist[i].message);
    }
    fclose(f);
    chmod(tmp, 0600);
    rename(tmp, path);
}

static void load_state(void) {
    pthread_mutex_lock(&g_mu);
    char path[320];
    snprintf(path, sizeof(path), "%s/config.json", g_data_dir);
    FILE *f = fopen(path, "r");
    if (f) {
        char buf[512];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = '\0';
        fclose(f);
        g_cfg.schedule_enabled = parse_json_int(buf, "schedule_enabled", 0) ? 1 : 0;
        parse_json_str(buf, "schedule_mode", g_cfg.schedule_mode, sizeof(g_cfg.schedule_mode));
        parse_json_str(buf, "daily_time", g_cfg.daily_time, sizeof(g_cfg.daily_time));
        g_cfg.interval_hours = parse_json_int(buf, "interval_hours", 12);
        g_cfg.wait_seconds = parse_json_int(buf, "wait_seconds", 5);
        g_cfg.probe_public_ip = parse_json_int(buf, "probe_public_ip", 1) ? 1 : 0;
        if (strcmp(g_cfg.schedule_mode, "daily") != 0 && strcmp(g_cfg.schedule_mode, "interval") != 0)
            strcpy(g_cfg.schedule_mode, "daily");
        if (g_cfg.interval_hours < 1) g_cfg.interval_hours = 12;
        if (g_cfg.wait_seconds < 3 || g_cfg.wait_seconds > 60) g_cfg.wait_seconds = 5;
    } else {
        save_config_locked();
    }
    snprintf(path, sizeof(path), "%s/history.tsv", g_data_dir);
    f = fopen(path, "r");
    g_hcnt = 0;
    if (f) {
        char ln[512];
        while (g_hcnt < MAX_HIST && fgets(ln, sizeof(ln), f)) {
            ln[strcspn(ln, "\r\n")] = '\0';
            Record r; memset(&r, 0, sizeof(r));
            char *p = ln, *tok;
            int col = 0;
            while ((tok = strsep(&p, "\t")) != NULL) {
                if (col == 0) snprintf(r.timestamp, sizeof(r.timestamp), "%s", tok);
                else if (col == 1) snprintf(r.trigger, sizeof(r.trigger), "%s", tok);
                else if (col == 2) snprintf(r.old_ppp, sizeof(r.old_ppp), "%s", tok);
                else if (col == 3) snprintf(r.new_ppp, sizeof(r.new_ppp), "%s", tok);
                else if (col == 4) snprintf(r.old_public, sizeof(r.old_public), "%s", tok);
                else if (col == 5) snprintf(r.new_public, sizeof(r.new_public), "%s", tok);
                else if (col == 6) r.success = atoi(tok);
                else if (col == 7) snprintf(r.message, sizeof(r.message), "%s", tok);
                col++;
            }
            if (r.timestamp[0]) g_hist[g_hcnt++] = r;
        }
        fclose(f);
    }
    pthread_mutex_unlock(&g_mu);
}

static bool has_pppd(void) {
    char buf[128] = "";
    run_cmd("ps | grep '[p]ppd'", buf, sizeof(buf));
    return buf[0] != '\0';
}

static void get_ppp_ip(char *out, size_t outsz) {
    out[0] = '\0';
    char buf[512] = "";
    run_cmd("ifconfig ppp0 2>/dev/null", buf, sizeof(buf));
    const char *p = strstr(buf, "inet addr:");
    if (p) {
        p += 10;
        size_t j = 0;
        while (*p && (isdigit((unsigned char)*p) || *p == '.') && j + 1 < outsz) out[j++] = *p++;
        out[j] = '\0';
    }
}

static void get_public_ip(char *out, size_t outsz) {
    out[0] = '\0';
    const char *urls[] = {"http://ip.3322.net", "http://myip.ipip.net/s", "http://ifconfig.me/ip"};
    for (int i = 0; i < 3; i++) {
        char cmd[160], buf[128] = "";
        snprintf(cmd, sizeof(cmd), "wget -qO- -T 3 '%s' 2>/dev/null", urls[i]);
        run_cmd(cmd, buf, sizeof(buf));
        buf[strcspn(buf, "\r\n ")] = '\0';
        if (strlen(buf) >= 7 && strlen(buf) <= 45 && !strchr(buf, '<')) {
            snprintf(out, outsz, "%s", buf);
            return;
        }
    }
}

static Record do_redial(const char *trigger, int wait_sec) {
    Record rec;
    memset(&rec, 0, sizeof(rec));
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(rec.timestamp, sizeof(rec.timestamp), "%Y-%m-%d %H:%M:%S", &tmv);
    snprintf(rec.trigger, sizeof(rec.trigger), "%s", trigger);

    pthread_mutex_lock(&g_mu);
    if (g_redialing) {
        pthread_mutex_unlock(&g_mu);
        rec.success = 0;
        strcpy(rec.message, "已有重拨任务正在进行中");
        return rec;
    }
    g_redialing = 1;
    int probe = g_cfg.probe_public_ip;
    pthread_mutex_unlock(&g_mu);

    get_ppp_ip(rec.old_ppp, sizeof(rec.old_ppp));
    if (!has_pppd() && !rec.old_ppp[0]) {
        rec.success = 0;
        strcpy(rec.message, "未检测到 PPPoE 拨号（需光猫桥接且路由器 PPPoE 上网）");
    } else {
        if (probe) get_public_ip(rec.old_public, sizeof(rec.old_public));
        run_cmd("killall -HUP pppd >/dev/null 2>&1", NULL, 0);
        if (wait_sec < 3) wait_sec = 3;
        sleep((unsigned int)wait_sec);
        for (int i = 0; i < 20; i++) {
            get_ppp_ip(rec.new_ppp, sizeof(rec.new_ppp));
            if (rec.new_ppp[0]) break;
            sleep(1);
        }
        if (probe && rec.new_ppp[0]) {
            sleep(1);
            get_public_ip(rec.new_public, sizeof(rec.new_public));
        }
        if (rec.new_ppp[0]) {
            rec.success = 1;
            if (strcmp(rec.old_ppp, rec.new_ppp) != 0 ||
                (rec.old_public[0] && rec.new_public[0] && strcmp(rec.old_public, rec.new_public) != 0)) {
                strcpy(rec.message, "重拨成功，IP 已更新");
            } else {
                strcpy(rec.message, "重拨成功（运营商复用原 IP，可适当增大等待秒数）");
            }
        } else {
            rec.success = 0;
            strcpy(rec.message, "已触发重拨，但 20 秒内未检测到 ppp0 新地址");
        }
    }

    pthread_mutex_lock(&g_mu);
    if (g_hcnt < MAX_HIST) {
        memmove(&g_hist[1], &g_hist[0], (size_t)g_hcnt * sizeof(Record));
        g_hcnt++;
    } else {
        memmove(&g_hist[1], &g_hist[0], (MAX_HIST - 1) * sizeof(Record));
    }
    g_hist[0] = rec;
    save_history_locked();
    g_last_run = time(NULL);
    g_redialing = 0;
    pthread_mutex_unlock(&g_mu);
    return rec;
}

static void *sched_loop(void *arg) {
    (void)arg;
    g_last_run = time(NULL);
    for (;;) {
        sleep(20);
        pthread_mutex_lock(&g_mu);
        Config c = g_cfg;
        int busy = g_redialing;
        time_t lrun = g_last_run;
        char lday[16]; snprintf(lday, sizeof(lday), "%s", g_last_day);
        pthread_mutex_unlock(&g_mu);
        if (!c.schedule_enabled || busy) continue;
        time_t now = time(NULL);
        struct tm tmv; localtime_r(&now, &tmv);
        if (strcmp(c.schedule_mode, "daily") == 0) {
            char today[16], hhmm[8];
            strftime(today, sizeof(today), "%Y-%m-%d", &tmv);
            strftime(hhmm, sizeof(hhmm), "%H:%M", &tmv);
            if (strcmp(hhmm, c.daily_time) == 0 && strcmp(lday, today) != 0) {
                pthread_mutex_lock(&g_mu);
                snprintf(g_last_day, sizeof(g_last_day), "%s", today);
                pthread_mutex_unlock(&g_mu);
                do_redial("schedule", c.wait_seconds);
            }
        } else {
            if (now - lrun >= (time_t)c.interval_hours * 3600) {
                do_redial("schedule", c.wait_seconds);
            }
        }
    }
    return NULL;
}

static void send_resp(int fd, int code, const char *ct, const char *body, size_t blen) {
    char hdr[256];
    const char *msg = (code == 200) ? "OK" : (code == 400 ? "Bad Request" : "Not Found");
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
    char req[4096];
    ssize_t n = read(fd, req, sizeof(req) - 1);
    if (n <= 0) { close(fd); return; }
    req[n] = '\0';
    char method[16] = "", rawpath[256] = "";
    sscanf(req, "%15s %255s", method, rawpath);
    int probe = (strstr(rawpath, "probe=1") != NULL);
    char *q = strchr(rawpath, '?');
    if (q) *q = '\0';
    const char *body = strstr(req, "\r\n\r\n");
    body = body ? (body + 4) : "";

    if (strcmp(rawpath, "/health") == 0) {
        send_json(fd, 200, "{\"status\":\"ok\",\"plugin\":\"pppoe-redial\"}");
    } else if (strcmp(rawpath, "/api/status") == 0) {
        char ppp[32] = "", pub[48] = "", nows[32] = "";
        get_ppp_ip(ppp, sizeof(ppp));
        bool pppoe_ready = (ppp[0] != '\0') || has_pppd();
        if (probe) get_public_ip(pub, sizeof(pub));
        time_t now = time(NULL); struct tm tmv; localtime_r(&now, &tmv);
        strftime(nows, sizeof(nows), "%Y-%m-%d %H:%M:%S", &tmv);

        pthread_mutex_lock(&g_mu);
        Config c = g_cfg;
        int busy = g_redialing;
        int hc = g_hcnt;
        Record hcopy[MAX_HIST];
        memcpy(hcopy, g_hist, (size_t)hc * sizeof(Record));
        pthread_mutex_unlock(&g_mu);

        char *out = malloc(32768);
        size_t pos = 0;
        pos += (size_t)snprintf(out + pos, 32768 - pos,
            "{\"ppp_ip\":\"%s\",\"pppoe_ready\":%s,\"public_ip\":\"%s\",\"redialing\":%s,\"router_now\":\"%s\","
            "\"config\":{\"schedule_enabled\":%s,\"schedule_mode\":\"%s\",\"daily_time\":\"%s\",\"interval_hours\":%d,\"wait_seconds\":%d,\"probe_public_ip\":%s},"
            "\"history\":[",
            ppp, pppoe_ready ? "true" : "false", pub, busy ? "true" : "false", nows,
            c.schedule_enabled ? "true" : "false", c.schedule_mode, c.daily_time,
            c.interval_hours, c.wait_seconds, c.probe_public_ip ? "true" : "false");
        for (int i = 0; i < hc && pos < 30000; i++) {
            char em[256]; json_escape(hcopy[i].message, em, sizeof(em));
            pos += (size_t)snprintf(out + pos, 32768 - pos,
                "%s{\"timestamp\":\"%s\",\"trigger\":\"%s\",\"old_ppp\":\"%s\",\"new_ppp\":\"%s\",\"old_public\":\"%s\",\"new_public\":\"%s\",\"success\":%s,\"message\":\"%s\"}",
                i ? "," : "", hcopy[i].timestamp, hcopy[i].trigger, hcopy[i].old_ppp, hcopy[i].new_ppp,
                hcopy[i].old_public, hcopy[i].new_public, hcopy[i].success ? "true" : "false", em);
        }
        pos += (size_t)snprintf(out + pos, 32768 - pos, "]}");
        send_resp(fd, 200, "application/json; charset=utf-8", out, pos);
        free(out);
    } else if (strcmp(rawpath, "/api/config") == 0 && strcmp(method, "POST") == 0) {
        pthread_mutex_lock(&g_mu);
        g_cfg.schedule_enabled = parse_json_int(body, "schedule_enabled", g_cfg.schedule_enabled) ? 1 : 0;
        parse_json_str(body, "schedule_mode", g_cfg.schedule_mode, sizeof(g_cfg.schedule_mode));
        parse_json_str(body, "daily_time", g_cfg.daily_time, sizeof(g_cfg.daily_time));
        g_cfg.interval_hours = parse_json_int(body, "interval_hours", g_cfg.interval_hours);
        g_cfg.wait_seconds = parse_json_int(body, "wait_seconds", g_cfg.wait_seconds);
        g_cfg.probe_public_ip = parse_json_int(body, "probe_public_ip", g_cfg.probe_public_ip) ? 1 : 0;
        if (strcmp(g_cfg.schedule_mode, "daily") != 0 && strcmp(g_cfg.schedule_mode, "interval") != 0)
            strcpy(g_cfg.schedule_mode, "daily");
        if (g_cfg.interval_hours < 1) g_cfg.interval_hours = 1;
        if (g_cfg.wait_seconds < 3) g_cfg.wait_seconds = 3;
        if (g_cfg.wait_seconds > 60) g_cfg.wait_seconds = 60;
        save_config_locked();
        pthread_mutex_unlock(&g_mu);
        send_json(fd, 200, "{\"ok\":true}");
    } else if (strcmp(rawpath, "/api/redial") == 0 && strcmp(method, "POST") == 0) {
        int w = parse_json_int(body, "wait_seconds", g_cfg.wait_seconds);
        Record rec = do_redial("manual", w);
        char em[256], resp[512];
        json_escape(rec.message, em, sizeof(em));
        snprintf(resp, sizeof(resp),
            "{\"ok\":%s,\"record\":{\"timestamp\":\"%s\",\"trigger\":\"%s\",\"old_ppp\":\"%s\",\"new_ppp\":\"%s\",\"new_public\":\"%s\",\"success\":%s,\"message\":\"%s\"}}",
            rec.success ? "true" : "false", rec.timestamp, rec.trigger, rec.old_ppp, rec.new_ppp,
            rec.new_public, rec.success ? "true" : "false", em);
        send_json(fd, 200, resp);
    } else if (strcmp(rawpath, "/api/clear-history") == 0 && strcmp(method, "POST") == 0) {
        pthread_mutex_lock(&g_mu);
        g_hcnt = 0;
        save_history_locked();
        pthread_mutex_unlock(&g_mu);
        send_json(fd, 200, "{\"ok\":true}");
    } else {
        serve_asset(fd, rawpath);
    }
    close(fd);
}

static void on_sighup(int sig) { (void)sig; load_state(); }

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, on_sighup);
    int port = atoi(env_or("RPKG_ADMIN_PORT", "19402"));
    snprintf(g_data_dir, sizeof(g_data_dir), "%s", env_or("RPKG_DATA_DIR", "/tmp/pppoe-redial-data"));
    snprintf(g_pkg_dir, sizeof(g_pkg_dir), "%s", env_or("RPKG_PKG_DIR", "."));
    load_state();

    pthread_t th;
    pthread_create(&th, NULL, sched_loop, NULL);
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
