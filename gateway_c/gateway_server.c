/*
 * Standalone Embedded Linux C Gateway for MYIR MYS-6ULX-IND (i.MX6 ARM Cortex-A7)
 * Project: Do An 1 (CE201 - UIT) - Group N06
 * Author: Mai The Hung (24520598)
 *
 * Features:
 *   - MQTT Subscriber: broker.emqx.io:1883, topic UIT_N06/IoT/Linux/ESP/Gateway
 *     -> Non-blocking poll() loop + periodic PINGREQ + QoS 1 PUBACK support
 *   - MQTT Publisher: thingsboard.cloud:1883 (token-based auth, MQTT 3.1.1 QoS 1)
 *     -> Batch connection reuse, {"ts": epoch_ms, "values": {...}} telemetry format
 *   - UDP DNS Resolver (static-glibc safe, no getaddrinfo NSS crash) + IP fallback
 *   - HTTP REST Server (Port 8080):
 *       POST /api/v1/telemetry      : direct HTTP ingestion
 *       GET  /api/v1/health         : health, per-node stats, latency & delivery metrics
 *       POST /api/v1/control/cloud  : simulate cloud online/offline for M4 30-min test
 *       POST /api/v1/control/config : update snf_interval_sec at runtime
 *   - M0/M1 JSON Schema Validator + Deduplication (Idempotency by message_id)
 *   - Atomic Persistent Storage (.dat.tmp -> .dat) + Ring-Buffer eviction of oldest SENT
 *   - Pure C MQTT 3.1.1 implementation - zero external MQTT library dependencies
 *
 * Compile (static ARM binary for MYIR board):
 *   arm-linux-gnueabihf-gcc -O2 -Wall -Wextra -static -o UIT_N06_Gateway gateway_server.c cJSON.c -lpthread
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/time.h>
#include <signal.h>
#include <pthread.h>
#include <poll.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "cJSON.h"

/* ============================================================
 *  CONFIGURATION
 * ============================================================ */
#define HTTP_PORT           8080
#define BUFFER_SIZE         8192
/*
 * MAX_RECORDS: du 3 node gui 1 ban tin/giay trong 60 phut (offline mode test M4)
 * 3 node x 60 msg/min x 60 min = 10800 ban tin
 */
#define MAX_RECORDS         10800
#define MAX_SENT_CACHE      1000
#define MAX_NODES           32
#define STORAGE_FILE        "gateway_records.dat"
#define STORAGE_TMP_FILE    "gateway_records.dat.tmp"
#define M4_CSV_FILE         "m4_24h_board.csv"
#define M4_CSV_INTERVAL_SEC 60
#define CONFIG_FILE         "gateway_config.json"

/* ---- Gia tri mac dinh (override boi gateway_config.json neu co) ---- */
#define DEFAULT_EMQX_HOST       "broker.emqx.io"
#define DEFAULT_EMQX_FALLBACK   "44.232.241.40"
#define DEFAULT_EMQX_PORT       1883
#define DEFAULT_EMQX_SUB_TOPIC  "UIT_N06/IoT/Linux/ESP/Gateway"
#define DEFAULT_EMQX_CLIENT_ID  "UIT_N06_GW_SUB_imx6"

#define DEFAULT_TB_HOST         "thingsboard.cloud"
#define DEFAULT_TB_FALLBACK     "44.193.166.37"
#define DEFAULT_TB_PORT         1883
#define DEFAULT_TB_TOKEN        "imx6_linux_gateway_uit"
#define DEFAULT_TB_CLIENT_ID    "UIT_N06_GW_PUB_imx6"
#define DEFAULT_TB_PUB_TOPIC    "v1/devices/me/telemetry"

#define DEFAULT_DNS_SERVER      "8.8.8.8"
#define DEFAULT_SNF_INTERVAL    5

#define MQTT_KEEPALIVE_SEC      60
#define MQTT_PING_INTERVAL_SEC  25
#define MQTT_PING_TIMEOUT_SEC   20
#define MQTT_RX_BUFSIZE         65536
#define DNS_CACHE_TTL_SEC       300

/* ============================================================
 *  DATA TYPES
 * ============================================================ */
typedef enum {
    STATUS_PENDING = 0,
    STATUS_SENT    = 1,
    STATUS_FAILED  = 2
} RecordStatus;

typedef struct {
    int          id;
    char         message_id[64];
    char         node_id[32];
    char         timestamp[32];
    double       temperature_c;
    int          has_temp;
    double       humidity_pct;
    int          has_hum;
    double       pm25_ug_m3;
    int          has_pm25;
    double       co2_ppm;
    int          has_co2;
    RecordStatus status;
    char         created_at[32];
    char         sent_at[32];
    int64_t      rx_epoch_ms;
    int64_t      node_epoch_ms;
} TelemetryRecord;

typedef struct {
    char     node_id[32];
    uint64_t received_count;
    uint64_t sent_count;
    uint64_t duplicate_count;
    char     first_seen[32];
    char     last_seen[32];
    char     first_message_id[64];
    char     last_message_id[64];
    uint64_t first_seq;
    uint64_t last_seq;
    int      has_seq_range;
} NodeStat;

typedef struct {
    uint64_t samples;
    int64_t  min_ms;
    int64_t  max_ms;
    int64_t  sum_ms;
    int64_t  last_ms;
} LatencyStat;

typedef struct {
    char   host[128];
    char   ip[32];
    time_t resolved_at;
} DnsCacheEntry;

/* ============================================================
 *  GLOBAL STATE
 * ============================================================ */
static TelemetryRecord  g_records[MAX_RECORDS];
static int              g_record_count        = 0;
static int              g_next_id             = 1;
static pthread_mutex_t  g_lock                = PTHREAD_MUTEX_INITIALIZER;
static volatile int     g_running             = 1;
static int              g_cloud_online        = 1;  /* 1=online, 0=offline (store mode) */
static time_t           g_start_time          = 0;
static volatile int     g_mqtt_sub_connected  = 0;

/* M4 Metrics */
static NodeStat         g_nodes[MAX_NODES];
static int              g_node_count          = 0;
static uint64_t         g_total_received      = 0;
static uint64_t         g_total_sent          = 0;
static uint64_t         g_total_duplicates    = 0;
static uint64_t         g_total_invalid       = 0;
static uint64_t         g_buffer_evicted_sent = 0;
static uint64_t         g_buffer_dropped_full = 0;
static uint64_t         g_sub_reconnects      = 0;
static LatencyStat      g_e2e_latency         = {0, 0, 0, 0, 0};
static LatencyStat      g_gw_latency          = {0, 0, 0, 0, 0};

/* ---- Cau hinh co the thay doi qua gateway_config.json ---- */
static char g_emqx_host[128]        = DEFAULT_EMQX_HOST;
static char g_emqx_fallback_ip[32]  = DEFAULT_EMQX_FALLBACK;
static int  g_emqx_port             = DEFAULT_EMQX_PORT;
static char g_emqx_topic[128]       = DEFAULT_EMQX_SUB_TOPIC;
static char g_emqx_client_id[64]    = DEFAULT_EMQX_CLIENT_ID;

static char g_tb_host[128]          = DEFAULT_TB_HOST;
static char g_tb_fallback_ip[32]    = DEFAULT_TB_FALLBACK;
static int  g_tb_port               = DEFAULT_TB_PORT;
static char g_tb_token[128]         = DEFAULT_TB_TOKEN;
static char g_tb_client_id[64]      = DEFAULT_TB_CLIENT_ID;
static char g_tb_pub_topic[128]     = DEFAULT_TB_PUB_TOPIC;

static char g_dns_server[32]        = DEFAULT_DNS_SERVER;
static int  g_snf_interval          = DEFAULT_SNF_INTERVAL;

static DnsCacheEntry   g_dns_cache[4];
static pthread_mutex_t g_dns_lock = PTHREAD_MUTEX_INITIALIZER;

/* ============================================================
 *  TIME & METRIC HELPERS
 * ============================================================ */
static int64_t get_epoch_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000LL + (int64_t)(tv.tv_usec / 1000);
}

static void get_iso8601_time(char *buf, size_t max_len) {
    time_t now = time(NULL);
    struct tm tm_info;
    gmtime_r(&now, &tm_info);
    strftime(buf, max_len, "%Y-%m-%dT%H:%M:%SZ", &tm_info);
}

/*
 * Convert civil UTC date (Howard Hinnant algorithm) to days since 1970-01-01.
 * Avoids timegm()/TZ portability issues in static ARM builds.
 */
static int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= (m <= 2);
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

/*
 * Parse ISO-8601 UTC timestamp (e.g. "2026-12-08T12:34:56Z" or with ".123Z")
 * Returns epoch milliseconds, or 0 if invalid.
 */
static int64_t parse_iso8601_epoch_ms(const char *ts) {
    if (!ts || !ts[0]) return 0;
    int yr = 0, mo = 0, dy = 0, hr = 0, mn = 0, sc = 0, ms = 0;
    int matched = sscanf(ts, "%d-%d-%dT%d:%d:%d", &yr, &mo, &dy, &hr, &mn, &sc);
    if (matched < 6) {
        matched = sscanf(ts, "%d-%d-%d %d:%d:%d", &yr, &mo, &dy, &hr, &mn, &sc);
    }
    if (matched < 6) return 0;
    if (yr < 2020 || mo < 1 || mo > 12 || dy < 1 || dy > 31 ||
        hr < 0 || hr > 23 || mn < 0 || mn > 59 || sc < 0 || sc > 60) {
        return 0;
    }
    const char *dot = strchr(ts, '.');
    if (dot) {
        int digits = 0;
        int frac = 0;
        for (const char *p = dot + 1; *p >= '0' && *p <= '9' && digits < 3; p++) {
            frac = frac * 10 + (*p - '0');
            digits++;
        }
        while (digits < 3) { frac *= 10; digits++; }
        ms = frac;
    }

    int64_t days = days_from_civil(yr, (unsigned)mo, (unsigned)dy);
    int64_t sec  = days * 86400LL + hr * 3600LL + mn * 60LL + sc;
    return sec * 1000LL + ms;
}

static void record_latency_sample(LatencyStat *stat, int64_t sample_ms) {
    if (sample_ms < 0 || sample_ms > 7LL * 86400LL * 1000LL) return;
    if (stat->samples == 0 || sample_ms < stat->min_ms) stat->min_ms = sample_ms;
    if (sample_ms > stat->max_ms) stat->max_ms = sample_ms;
    stat->sum_ms += sample_ms;
    stat->last_ms = sample_ms;
    stat->samples++;
}

static NodeStat *get_or_create_node_stat_locked(const char *node_id) {
    for (int i = 0; i < g_node_count; i++) {
        if (strcmp(g_nodes[i].node_id, node_id) == 0) return &g_nodes[i];
    }
    if (g_node_count >= MAX_NODES) return NULL;
    NodeStat *ns = &g_nodes[g_node_count++];
    memset(ns, 0, sizeof(*ns));
    snprintf(ns->node_id, sizeof(ns->node_id), "%s", node_id);
    return ns;
}

/*
 * Parse trailing numeric sequence from message_id (e.g. "esp32_01-1797000000-000042" -> 42).
 * Returns 1 on success, 0 if no trailing numeric sequence is found.
 */
static int parse_msg_seq(const char *msg_id, uint64_t *out_seq) {
    if (!msg_id || !msg_id[0]) return 0;
    const char *dash = strrchr(msg_id, '-');
    const char *p = dash ? (dash + 1) : msg_id;
    if (!*p) return 0;
    uint64_t val = 0;
    for (const char *c = p; *c; c++) {
        if (*c < '0' || *c > '9') return 0;
        val = val * 10ULL + (uint64_t)(*c - '0');
    }
    *out_seq = val;
    return 1;
}

static void update_node_stat_on_insert_locked(NodeStat *ns, const TelemetryRecord *r) {
    if (!ns) return;
    if (ns->received_count == 0) {
        snprintf(ns->first_seen,       sizeof(ns->first_seen),       "%s", r->created_at);
        snprintf(ns->first_message_id, sizeof(ns->first_message_id), "%s", r->message_id);
    }
    ns->received_count++;
    snprintf(ns->last_seen,       sizeof(ns->last_seen),       "%s", r->created_at);
    snprintf(ns->last_message_id, sizeof(ns->last_message_id), "%s", r->message_id);

    uint64_t seq = 0;
    if (parse_msg_seq(r->message_id, &seq) && seq > 0) {
        if (!ns->has_seq_range) {
            ns->first_seq = seq;
            ns->last_seq  = seq;
            ns->has_seq_range = 1;
        } else {
            if (seq < ns->first_seq) ns->first_seq = seq;
            if (seq > ns->last_seq)  ns->last_seq  = seq;
        }
    }
}

/* ============================================================
 *  CONFIGURATION LOADER
 * ============================================================ */
static void load_config(void) {
    FILE *f = fopen(CONFIG_FILE, "r");
    if (!f) {
        printf("[CONFIG] '%s' not found, using built-in defaults.\n", CONFIG_FILE);
        return;
    }

    char buf[4096];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (n == 0) return;
    buf[n] = '\0';

    cJSON *cfg = cJSON_Parse(buf);
    if (!cfg) {
        fprintf(stderr, "[CONFIG] JSON parse error in '%s'\n", CONFIG_FILE);
        return;
    }

    cJSON *v;
    if ((v = cJSON_GetObjectItem(cfg, "emqx_host")) && cJSON_IsString(v) && v->valuestring[0])
        snprintf(g_emqx_host, sizeof(g_emqx_host), "%s", v->valuestring);
    if ((v = cJSON_GetObjectItem(cfg, "emqx_fallback_ip")) && cJSON_IsString(v) && v->valuestring[0])
        snprintf(g_emqx_fallback_ip, sizeof(g_emqx_fallback_ip), "%s", v->valuestring);
    if ((v = cJSON_GetObjectItem(cfg, "emqx_port")) && cJSON_IsNumber(v))
        g_emqx_port = (int)v->valuedouble;
    if ((v = cJSON_GetObjectItem(cfg, "emqx_topic")) && cJSON_IsString(v) && v->valuestring[0])
        snprintf(g_emqx_topic, sizeof(g_emqx_topic), "%s", v->valuestring);
    if ((v = cJSON_GetObjectItem(cfg, "emqx_client_id")) && cJSON_IsString(v) && v->valuestring[0])
        snprintf(g_emqx_client_id, sizeof(g_emqx_client_id), "%s", v->valuestring);

    if ((v = cJSON_GetObjectItem(cfg, "tb_host")) && cJSON_IsString(v) && v->valuestring[0])
        snprintf(g_tb_host, sizeof(g_tb_host), "%s", v->valuestring);
    if ((v = cJSON_GetObjectItem(cfg, "tb_fallback_ip")) && cJSON_IsString(v) && v->valuestring[0])
        snprintf(g_tb_fallback_ip, sizeof(g_tb_fallback_ip), "%s", v->valuestring);
    if ((v = cJSON_GetObjectItem(cfg, "tb_port")) && cJSON_IsNumber(v))
        g_tb_port = (int)v->valuedouble;
    if ((v = cJSON_GetObjectItem(cfg, "tb_token")) && cJSON_IsString(v) && v->valuestring[0])
        snprintf(g_tb_token, sizeof(g_tb_token), "%s", v->valuestring);
    if ((v = cJSON_GetObjectItem(cfg, "tb_client_id")) && cJSON_IsString(v) && v->valuestring[0])
        snprintf(g_tb_client_id, sizeof(g_tb_client_id), "%s", v->valuestring);
    if ((v = cJSON_GetObjectItem(cfg, "tb_pub_topic")) && cJSON_IsString(v) && v->valuestring[0])
        snprintf(g_tb_pub_topic, sizeof(g_tb_pub_topic), "%s", v->valuestring);

    if ((v = cJSON_GetObjectItem(cfg, "dns_server")) && cJSON_IsString(v) && v->valuestring[0])
        snprintf(g_dns_server, sizeof(g_dns_server), "%s", v->valuestring);
    if ((v = cJSON_GetObjectItem(cfg, "snf_interval_sec")) && cJSON_IsNumber(v)) {
        int val = (int)v->valuedouble;
        if (val >= 1 && val <= 3600) g_snf_interval = val;
    }

    cJSON_Delete(cfg);
    printf("[CONFIG] Loaded from '%s':\n", CONFIG_FILE);
    printf("[CONFIG]   EMQX  : %s:%d (fallback=%s) topic=%s\n",
           g_emqx_host, g_emqx_port, g_emqx_fallback_ip, g_emqx_topic);
    printf("[CONFIG]   TB    : %s:%d (fallback=%s) topic=%s\n",
           g_tb_host, g_tb_port, g_tb_fallback_ip, g_tb_pub_topic);
    printf("[CONFIG]   DNS   : %s | SNF interval: %ds\n", g_dns_server, g_snf_interval);
}

/* ============================================================
 *  PERSISTENT STORAGE (ATOMIC WRITE)
 * ============================================================ */
#define STORAGE_MAGIC       0x4E303635U /* "N065" */

static void save_storage_to_disk(void) {
    FILE *f = fopen(STORAGE_TMP_FILE, "wb");
    if (!f) {
        fprintf(stderr, "[STORAGE] Cannot open '%s' for write: %s\n",
                STORAGE_TMP_FILE, strerror(errno));
        return;
    }
    uint32_t magic     = STORAGE_MAGIC;
    uint32_t rec_size  = (uint32_t)sizeof(TelemetryRecord);
    uint32_t node_size = (uint32_t)sizeof(NodeStat);
    fwrite(&magic,                 sizeof(uint32_t),    1, f);
    fwrite(&rec_size,              sizeof(uint32_t),    1, f);
    fwrite(&node_size,             sizeof(uint32_t),    1, f);
    fwrite(&g_record_count,        sizeof(int),         1, f);
    fwrite(&g_next_id,             sizeof(int),         1, f);
    fwrite(&g_total_received,      sizeof(uint64_t),    1, f);
    fwrite(&g_total_sent,          sizeof(uint64_t),    1, f);
    fwrite(&g_total_duplicates,    sizeof(uint64_t),    1, f);
    fwrite(&g_total_invalid,       sizeof(uint64_t),    1, f);
    fwrite(&g_buffer_evicted_sent, sizeof(uint64_t),    1, f);
    fwrite(&g_buffer_dropped_full, sizeof(uint64_t),    1, f);
    fwrite(&g_sub_reconnects,      sizeof(uint64_t),    1, f);
    fwrite(&g_e2e_latency,         sizeof(LatencyStat), 1, f);
    fwrite(&g_gw_latency,          sizeof(LatencyStat), 1, f);
    fwrite(&g_node_count,          sizeof(int),         1, f);
    if (g_node_count > 0)
        fwrite(g_nodes, sizeof(NodeStat), g_node_count, f);
    if (g_record_count > 0)
        fwrite(g_records, sizeof(TelemetryRecord), g_record_count, f);
    fflush(f);
    fclose(f);
    if (rename(STORAGE_TMP_FILE, STORAGE_FILE) != 0) {
        fprintf(stderr, "[STORAGE] rename failed: %s\n", strerror(errno));
    }
}

static void load_storage_from_disk(void) {
    FILE *f = fopen(STORAGE_FILE, "rb");
    if (!f) return;
    uint32_t magic = 0, rec_size = 0, node_size = 0;
    if (fread(&magic,     sizeof(uint32_t), 1, f) != 1 ||
        fread(&rec_size,  sizeof(uint32_t), 1, f) != 1 ||
        fread(&node_size, sizeof(uint32_t), 1, f) != 1 ||
        magic != STORAGE_MAGIC ||
        rec_size != (uint32_t)sizeof(TelemetryRecord) ||
        node_size != (uint32_t)sizeof(NodeStat)) {
        fprintf(stderr, "[STORAGE] Incompatible or legacy '%s' format, starting fresh.\n", STORAGE_FILE);
        fclose(f);
        return;
    }
    if (fread(&g_record_count,        sizeof(int),         1, f) != 1 ||
        fread(&g_next_id,             sizeof(int),         1, f) != 1 ||
        fread(&g_total_received,      sizeof(uint64_t),    1, f) != 1 ||
        fread(&g_total_sent,          sizeof(uint64_t),    1, f) != 1 ||
        fread(&g_total_duplicates,    sizeof(uint64_t),    1, f) != 1 ||
        fread(&g_total_invalid,       sizeof(uint64_t),    1, f) != 1 ||
        fread(&g_buffer_evicted_sent, sizeof(uint64_t),    1, f) != 1 ||
        fread(&g_buffer_dropped_full, sizeof(uint64_t),    1, f) != 1 ||
        fread(&g_sub_reconnects,      sizeof(uint64_t),    1, f) != 1 ||
        fread(&g_e2e_latency,         sizeof(LatencyStat), 1, f) != 1 ||
        fread(&g_gw_latency,          sizeof(LatencyStat), 1, f) != 1 ||
        fread(&g_node_count,          sizeof(int),         1, f) != 1) {
        fclose(f);
        return;
    }
    if (g_record_count < 0 || g_record_count > MAX_RECORDS ||
        g_node_count < 0 || g_node_count > MAX_NODES) {
        fprintf(stderr, "[STORAGE] Invalid counts (records=%d, nodes=%d), resetting.\n",
                g_record_count, g_node_count);
        g_record_count = 0;
        g_node_count = 0;
        g_next_id = 1;
        fclose(f);
        return;
    }
    if (g_node_count > 0) {
        size_t ngot = fread(g_nodes, sizeof(NodeStat), g_node_count, f);
        g_node_count = (int)ngot;
    }
    if (g_record_count > 0) {
        size_t got = fread(g_records, sizeof(TelemetryRecord), g_record_count, f);
        if ((int)got != g_record_count) {
            fprintf(stderr, "[STORAGE] Warning: expected %d records, read %zu\n",
                    g_record_count, got);
            g_record_count = (int)got;
        }
    }
    fclose(f);
    printf("[STORAGE] Loaded %d records (%llu lifetime rx, %llu tx) from '%s'\n",
           g_record_count, (unsigned long long)g_total_received,
           (unsigned long long)g_total_sent, STORAGE_FILE);
}

static int find_record_by_message_id(const char *msg_id) {
    for (int i = 0; i < g_record_count; i++)
        if (strcmp(g_records[i].message_id, msg_id) == 0) return i;
    return -1;
}

static int find_record_index_by_id(int id) {
    for (int i = 0; i < g_record_count; i++)
        if (g_records[i].id == id) return i;
    return -1;
}

/*
 * Insert a new telemetry record (or detect duplicate).
 * Thread-safe. Returns 0 on success, -1 on buffer full.
 * Sets *out_is_new=1 for new, 0 for duplicate.
 */
static int insert_record(const char *node_id, const char *msg_id,
                          const char *timestamp, int64_t node_epoch_ms,
                          double temp, int has_temp,
                          double hum,  int has_hum,
                          double pm25, int has_pm25,
                          double co2,  int has_co2,
                          int *out_is_new, int *out_id) {
    pthread_mutex_lock(&g_lock);

    NodeStat *ns = get_or_create_node_stat_locked(node_id);

    /* Deduplication by message_id */
    int existing = find_record_by_message_id(msg_id);
    if (existing >= 0) {
        g_total_duplicates++;
        if (ns) ns->duplicate_count++;
        *out_is_new = 0;
        *out_id     = g_records[existing].id;
        pthread_mutex_unlock(&g_lock);
        return 0;
    }

    /* Keep recent SENT history bounded at MAX_SENT_CACHE to save flash I/O over 24h */
    int sent_in_buf = 0;
    int oldest_sent = -1;
    for (int i = 0; i < g_record_count; i++) {
        if (g_records[i].status == STATUS_SENT) {
            if (oldest_sent < 0) oldest_sent = i;
            sent_in_buf++;
        }
    }
    if (sent_in_buf >= MAX_SENT_CACHE && oldest_sent >= 0) {
        memmove(&g_records[oldest_sent], &g_records[oldest_sent + 1],
                (g_record_count - oldest_sent - 1) * sizeof(TelemetryRecord));
        g_record_count--;
        g_buffer_evicted_sent++;
    }

    /* Buffer management: evict oldest SENT record if full */
    if (g_record_count >= MAX_RECORDS) {
        int purge = -1;
        for (int i = 0; i < g_record_count; i++) {
            if (g_records[i].status == STATUS_SENT) { purge = i; break; }
        }
        if (purge >= 0) {
            memmove(&g_records[purge], &g_records[purge + 1],
                    (g_record_count - purge - 1) * sizeof(TelemetryRecord));
            g_record_count--;
            g_buffer_evicted_sent++;
        } else {
            g_buffer_dropped_full++;
            printf("[WARNING] Buffer full of PENDING records (%d)! Dropping new msg=%s.\n",
                   MAX_RECORDS, msg_id);
            pthread_mutex_unlock(&g_lock);
            return -1;
        }
    }

    TelemetryRecord *r = &g_records[g_record_count++];
    memset(r, 0, sizeof(*r));
    r->id = g_next_id++;
    snprintf(r->message_id, sizeof(r->message_id), "%s", msg_id);
    snprintf(r->node_id,    sizeof(r->node_id),    "%s", node_id);
    snprintf(r->timestamp,  sizeof(r->timestamp),  "%s", timestamp);
    r->temperature_c = temp;  r->has_temp = has_temp;
    r->humidity_pct  = hum;   r->has_hum  = has_hum;
    r->pm25_ug_m3    = pm25;  r->has_pm25 = has_pm25;
    r->co2_ppm       = co2;   r->has_co2  = has_co2;
    r->status        = STATUS_PENDING;
    r->rx_epoch_ms   = get_epoch_ms();
    r->node_epoch_ms = node_epoch_ms;
    get_iso8601_time(r->created_at, sizeof(r->created_at));

    g_total_received++;
    update_node_stat_on_insert_locked(ns, r);

    *out_is_new = 1;
    *out_id     = r->id;

    static int s_unsaved_inserts = 0;
    s_unsaved_inserts++;
    if (!g_cloud_online || s_unsaved_inserts >= 10) {
        save_storage_to_disk();
        s_unsaved_inserts = 0;
    }
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* ============================================================
 *  SHARED JSON PAYLOAD VALIDATION & INGESTION (M0/M1 SCHEMA)
 * ============================================================ */
static int ingest_json_payload(const char *payload,
                               int *out_is_new, int *out_rec_id,
                               char *out_node_id, size_t node_len,
                               char *out_msg_id, size_t msg_len,
                               char *err_buf, size_t err_len) {
    cJSON *root = cJSON_Parse(payload);
    if (!root) {
        pthread_mutex_lock(&g_lock);
        g_total_invalid++;
        pthread_mutex_unlock(&g_lock);
        snprintf(err_buf, err_len, "Malformed JSON");
        return -1;
    }

    cJSON *ver  = cJSON_GetObjectItem(root, "schema_version");
    cJSON *node = cJSON_GetObjectItem(root, "node_id");
    cJSON *msg  = cJSON_GetObjectItem(root, "message_id");
    cJSON *ts   = cJSON_GetObjectItem(root, "timestamp");
    cJSON *sens = cJSON_GetObjectItem(root, "sensors");

    if (!ver  || !cJSON_IsNumber(ver)  || (int)ver->valuedouble < 1 ||
        !node || !cJSON_IsString(node) || !node->valuestring[0] ||
        !msg  || !cJSON_IsString(msg)  || !msg->valuestring[0] ||
        !ts   || !cJSON_IsString(ts)   || !ts->valuestring[0] ||
        !sens || !cJSON_IsObject(sens)) {
        pthread_mutex_lock(&g_lock);
        g_total_invalid++;
        pthread_mutex_unlock(&g_lock);
        cJSON_Delete(root);
        snprintf(err_buf, err_len, "Missing or invalid required fields");
        return -1;
    }

    double temp = 0, hum = 0, pm25 = 0, co2 = 0;
    int    has_temp = 0, has_hum = 0, has_pm25 = 0, has_co2 = 0;

    cJSON *t = cJSON_GetObjectItem(sens, "temperature_c");
    if (t && cJSON_IsNumber(t)) { temp = t->valuedouble; has_temp = 1; }
    cJSON *h = cJSON_GetObjectItem(sens, "humidity_pct");
    if (h && cJSON_IsNumber(h)) { hum  = h->valuedouble; has_hum  = 1; }
    cJSON *p = cJSON_GetObjectItem(sens, "pm25_ug_m3");
    if (p && cJSON_IsNumber(p)) { pm25 = p->valuedouble; has_pm25 = 1; }
    cJSON *c = cJSON_GetObjectItem(sens, "co2_ppm");
    if (c && cJSON_IsNumber(c)) { co2  = c->valuedouble; has_co2  = 1; }

    int64_t node_epoch_ms = parse_iso8601_epoch_ms(ts->valuestring);

    snprintf(out_node_id, node_len, "%s", node->valuestring);
    snprintf(out_msg_id,  msg_len,  "%s", msg->valuestring);

    int rc = insert_record(node->valuestring, msg->valuestring, ts->valuestring,
                           node_epoch_ms,
                           temp, has_temp, hum, has_hum, pm25, has_pm25, co2, has_co2,
                           out_is_new, out_rec_id);
    cJSON_Delete(root);

    if (rc < 0) {
        snprintf(err_buf, err_len, "Gateway buffer full");
        return -2;
    }
    return 0;
}

/* ============================================================
 *  LIGHTWEIGHT UDP DNS RESOLVER (STATIC-GLIBC SAFE)
 * ============================================================ */
static int dns_query_a_record(const char *hostname, const char *dns_ip,
                              char *out_ip, size_t out_len) {
    uint8_t pkt[512];
    memset(pkt, 0, sizeof(pkt));

    uint16_t txid = (uint16_t)(get_epoch_ms() ^ (int64_t)getpid());
    pkt[0] = (txid >> 8) & 0xFF;
    pkt[1] = txid & 0xFF;
    pkt[2] = 0x01; /* Standard query, recursion desired */
    pkt[3] = 0x00;
    pkt[4] = 0x00; pkt[5] = 0x01; /* QDCOUNT = 1 */

    int pos = 12;
    const char *label_start = hostname;
    while (*label_start) {
        const char *dot = strchr(label_start, '.');
        size_t len = dot ? (size_t)(dot - label_start) : strlen(label_start);
        if (len == 0 || len > 63 || pos + 1 + (int)len + 5 >= (int)sizeof(pkt)) return -1;
        pkt[pos++] = (uint8_t)len;
        memcpy(pkt + pos, label_start, len);
        pos += (int)len;
        if (!dot) break;
        label_start = dot + 1;
    }
    pkt[pos++] = 0x00;            /* Root label */
    pkt[pos++] = 0x00; pkt[pos++] = 0x01; /* QTYPE = A */
    pkt[pos++] = 0x00; pkt[pos++] = 0x01; /* QCLASS = IN */

    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) return -1;

    struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in dns_addr;
    memset(&dns_addr, 0, sizeof(dns_addr));
    dns_addr.sin_family = AF_INET;
    dns_addr.sin_port   = htons(53);
    if (inet_pton(AF_INET, dns_ip, &dns_addr.sin_addr) <= 0) {
        close(sock);
        return -1;
    }

    if (sendto(sock, pkt, pos, 0, (struct sockaddr *)&dns_addr, sizeof(dns_addr)) < 0) {
        close(sock);
        return -1;
    }

    uint8_t resp[512];
    int rlen = (int)recvfrom(sock, resp, sizeof(resp), 0, NULL, NULL);
    close(sock);

    if (rlen < 12) return -1;
    if (resp[0] != pkt[0] || resp[1] != pkt[1]) return -1;
    if ((resp[3] & 0x0F) != 0) return -1; /* RCODE != 0 */

    int qdcount = (resp[4] << 8) | resp[5];
    int ancount = (resp[6] << 8) | resp[7];
    if (ancount <= 0) return -1;

    int off = 12;
    for (int q = 0; q < qdcount; q++) {
        while (off < rlen) {
            uint8_t l = resp[off];
            if ((l & 0xC0) == 0xC0) { off += 2; break; }
            off++;
            if (l == 0) break;
            off += l;
        }
        off += 4; /* QTYPE + QCLASS */
        if (off > rlen) return -1;
    }

    for (int a = 0; a < ancount && off + 10 <= rlen; a++) {
        /* Skip NAME */
        if ((resp[off] & 0xC0) == 0xC0) {
            off += 2;
        } else {
            while (off < rlen) {
                uint8_t l = resp[off];
                if ((l & 0xC0) == 0xC0) { off += 2; break; }
                off++;
                if (l == 0) break;
                off += l;
            }
        }
        if (off + 10 > rlen) break;
        uint16_t rtype  = (resp[off] << 8) | resp[off + 1];
        uint16_t rclass = (resp[off + 2] << 8) | resp[off + 3];
        uint16_t rdlen  = (resp[off + 8] << 8) | resp[off + 9];
        off += 10;
        if (off + rdlen > rlen) break;

        if (rtype == 1 && rclass == 1 && rdlen == 4) {
            struct in_addr addr;
            memcpy(&addr, resp + off, 4);
            if (inet_ntop(AF_INET, &addr, out_ip, (socklen_t)out_len)) {
                return 0;
            }
        }
        off += rdlen;
    }
    return -1;
}

static void resolve_host_ipv4(const char *host, const char *fallback_ip,
                              char *out_ip, size_t out_len) {
    struct in_addr dummy;
    if (inet_pton(AF_INET, host, &dummy) == 1) {
        snprintf(out_ip, out_len, "%s", host);
        return;
    }

    time_t now = time(NULL);
    pthread_mutex_lock(&g_dns_lock);
    for (int i = 0; i < 4; i++) {
        if (strcmp(g_dns_cache[i].host, host) == 0 &&
            g_dns_cache[i].ip[0] &&
            (now - g_dns_cache[i].resolved_at) < DNS_CACHE_TTL_SEC) {
            snprintf(out_ip, out_len, "%s", g_dns_cache[i].ip);
            pthread_mutex_unlock(&g_dns_lock);
            return;
        }
    }
    pthread_mutex_unlock(&g_dns_lock);

    char resolved[32] = {0};
    if (dns_query_a_record(host, g_dns_server, resolved, sizeof(resolved)) == 0 ||
        dns_query_a_record(host, "1.1.1.1", resolved, sizeof(resolved)) == 0) {
        pthread_mutex_lock(&g_dns_lock);
        int slot = -1;
        for (int i = 0; i < 4; i++) {
            if (strcmp(g_dns_cache[i].host, host) == 0 || !g_dns_cache[i].host[0]) {
                slot = i;
                break;
            }
        }
        if (slot < 0) slot = 0;
        snprintf(g_dns_cache[slot].host, sizeof(g_dns_cache[slot].host), "%s", host);
        snprintf(g_dns_cache[slot].ip,   sizeof(g_dns_cache[slot].ip),   "%s", resolved);
        g_dns_cache[slot].resolved_at = now;
        pthread_mutex_unlock(&g_dns_lock);

        snprintf(out_ip, out_len, "%s", resolved);
        return;
    }

    if (fallback_ip && fallback_ip[0]) {
        snprintf(out_ip, out_len, "%s", fallback_ip);
    } else if (strcmp(host, "thingsboard.cloud") == 0) {
        snprintf(out_ip, out_len, "%s", DEFAULT_TB_FALLBACK);
    } else if (strcmp(host, "broker.emqx.io") == 0) {
        snprintf(out_ip, out_len, "%s", DEFAULT_EMQX_FALLBACK);
    } else {
        out_ip[0] = '\0';
    }
}

/* ============================================================
 *  PURE C MQTT 3.1.1 IMPLEMENTATION
 * ============================================================ */
static int send_all(int sock, const uint8_t *buf, int len) {
    int total = 0;
    while (total < len) {
        int s = (int)send(sock, buf + total, len - total, 0);
        if (s <= 0) return -1;
        total += s;
    }
    return total;
}

static int recv_exact(int sock, uint8_t *buf, int n) {
    int total = 0;
    while (total < n) {
        int r = (int)recv(sock, buf + total, n - total, 0);
        if (r <= 0) return -1;
        total += r;
    }
    return total;
}

static int mqtt_encode_len(uint8_t *buf, int length) {
    int i = 0;
    do {
        uint8_t b = length % 128;
        length /= 128;
        if (length > 0) b |= 0x80;
        buf[i++] = b;
    } while (length > 0);
    return i;
}

static int mqtt_build_connect(uint8_t *buf, int bufsize,
                               const char *client_id,
                               const char *username,
                               const char *password,
                               int clean_session) {
    uint8_t vh[512];
    int vh_len = 0;

    vh[vh_len++] = 0x00; vh[vh_len++] = 0x04;
    vh[vh_len++] = 'M';  vh[vh_len++] = 'Q';
    vh[vh_len++] = 'T';  vh[vh_len++] = 'T';
    vh[vh_len++] = 0x04; /* MQTT 3.1.1 */

    uint8_t flags = clean_session ? 0x02 : 0x00;
    if (username && username[0]) flags |= 0x80;
    if (password && password[0]) flags |= 0x40;
    vh[vh_len++] = flags;

    vh[vh_len++] = (MQTT_KEEPALIVE_SEC >> 8) & 0xFF;
    vh[vh_len++] =  MQTT_KEEPALIVE_SEC       & 0xFF;

    int cid_len = (int)strlen(client_id);
    if (vh_len + 2 + cid_len > (int)sizeof(vh)) return -1;
    vh[vh_len++] = (cid_len >> 8) & 0xFF;
    vh[vh_len++] =  cid_len       & 0xFF;
    memcpy(vh + vh_len, client_id, cid_len);
    vh_len += cid_len;

    if (username && username[0]) {
        int ulen = (int)strlen(username);
        if (vh_len + 2 + ulen > (int)sizeof(vh)) return -1;
        vh[vh_len++] = (ulen >> 8) & 0xFF;
        vh[vh_len++] =  ulen       & 0xFF;
        memcpy(vh + vh_len, username, ulen);
        vh_len += ulen;
    }
    if (password && password[0]) {
        int plen = (int)strlen(password);
        if (vh_len + 2 + plen > (int)sizeof(vh)) return -1;
        vh[vh_len++] = (plen >> 8) & 0xFF;
        vh[vh_len++] =  plen       & 0xFF;
        memcpy(vh + vh_len, password, plen);
        vh_len += plen;
    }

    buf[0] = 0x10;
    int lb = mqtt_encode_len(buf + 1, vh_len);
    if (1 + lb + vh_len > bufsize) return -1;
    memcpy(buf + 1 + lb, vh, vh_len);
    return 1 + lb + vh_len;
}

static int mqtt_build_subscribe(uint8_t *buf, const char *topic, uint16_t pkt_id, uint8_t qos) {
    int topic_len = (int)strlen(topic);
    int remaining = 2 + 2 + topic_len + 1;

    buf[0] = 0x82;
    int lb = mqtt_encode_len(buf + 1, remaining);
    uint8_t *p = buf + 1 + lb;

    *p++ = (pkt_id >> 8) & 0xFF;
    *p++ =  pkt_id       & 0xFF;
    *p++ = (topic_len >> 8) & 0xFF;
    *p++ =  topic_len       & 0xFF;
    memcpy(p, topic, topic_len);
    p += topic_len;
    *p++ = qos;

    return (int)(p - buf);
}

static int mqtt_build_publish_qos1(uint8_t *buf, int bufsize,
                                    const char *topic,
                                    uint16_t pkt_id,
                                    const uint8_t *payload, int payload_len) {
    int topic_len = (int)strlen(topic);
    int remaining = 2 + topic_len + 2 + payload_len;

    buf[0] = 0x32; /* PUBLISH, QoS=1 */
    int lb = mqtt_encode_len(buf + 1, remaining);
    if (1 + lb + remaining > bufsize) return -1;
    uint8_t *p = buf + 1 + lb;

    *p++ = (topic_len >> 8) & 0xFF;
    *p++ =  topic_len       & 0xFF;
    memcpy(p, topic, topic_len);
    p += topic_len;
    *p++ = (pkt_id >> 8) & 0xFF;
    *p++ =  pkt_id       & 0xFF;
    memcpy(p, payload, payload_len);
    p += payload_len;

    return (int)(p - buf);
}

static int mqtt_build_puback(uint8_t *buf, uint16_t pkt_id) {
    buf[0] = 0x40;
    buf[1] = 0x02;
    buf[2] = (pkt_id >> 8) & 0xFF;
    buf[3] =  pkt_id       & 0xFF;
    return 4;
}

static int mqtt_build_pingreq(uint8_t *buf) {
    buf[0] = 0xC0; buf[1] = 0x00; return 2;
}

static int mqtt_build_disconnect(uint8_t *buf) {
    buf[0] = 0xE0; buf[1] = 0x00; return 2;
}

static int mqtt_recv_packet(int sock, uint8_t *buf, int bufsize, int *pkt_total_len) {
    if (recv_exact(sock, buf, 1) < 0) return -1;
    int idx = 1;

    int remaining = 0, multiplier = 1;
    uint8_t b;
    do {
        if (recv_exact(sock, &b, 1) < 0) return -1;
        buf[idx++] = b;
        remaining += (b & 0x7F) * multiplier;
        multiplier *= 128;
        if (multiplier > 128 * 128 * 128) return -1;
    } while (b & 0x80);

    if (remaining > 0) {
        if (idx + remaining > bufsize) {
            uint8_t drain[256];
            int left = remaining;
            while (left > 0) {
                int chunk = left > (int)sizeof(drain) ? (int)sizeof(drain) : left;
                if (recv_exact(sock, drain, chunk) < 0) return -1;
                left -= chunk;
            }
            return -2;
        }
        if (recv_exact(sock, buf + idx, remaining) < 0) return -1;
    }

    *pkt_total_len = idx + remaining;
    return (buf[0] >> 4) & 0x0F;
}

static int tcp_connect(const char *host, const char *fallback_ip, int port) {
    char ip_str[32] = {0};
    resolve_host_ipv4(host, fallback_ip, ip_str, sizeof(ip_str));

    if (!ip_str[0]) {
        fprintf(stderr, "[NET] Could not resolve '%s'\n", host);
        return -1;
    }

    struct sockaddr_in serv_addr;
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port   = htons(port);

    if (inet_pton(AF_INET, ip_str, &serv_addr.sin_addr) <= 0) {
        fprintf(stderr, "[NET] Invalid IP address for '%s' (%s)\n", host, ip_str);
        return -1;
    }

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) return -1;

    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(sock, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0) {
        fprintf(stderr, "[NET] TCP connect to %s (%s):%d failed: %s\n",
                host, ip_str, port, strerror(errno));
        close(sock);
        /* Invalidate DNS cache on failure */
        pthread_mutex_lock(&g_dns_lock);
        for (int i = 0; i < 4; i++) {
            if (strcmp(g_dns_cache[i].host, host) == 0) g_dns_cache[i].resolved_at = 0;
        }
        pthread_mutex_unlock(&g_dns_lock);
        return -1;
    }

    return sock;
}

static int mqtt_do_connect(int sock,
                            const char *client_id,
                            const char *username,
                            const char *password,
                            int clean_session) {
    uint8_t buf[512];
    int len = mqtt_build_connect(buf, sizeof(buf), client_id, username, password, clean_session);
    if (len < 0 || send_all(sock, buf, len) < 0) return -1;

    int pkt_len;
    int type = mqtt_recv_packet(sock, buf, sizeof(buf), &pkt_len);
    if (type != 2 || pkt_len < 4) {
        fprintf(stderr, "[MQTT] Expected CONNACK (2), got type %d\n", type);
        return -1;
    }
    uint8_t return_code = buf[3];
    if (return_code != 0) {
        const char *reasons[] = {
            "Accepted", "Bad protocol version", "Client ID rejected",
            "Server unavailable", "Bad credentials", "Not authorized"
        };
        fprintf(stderr, "[MQTT] CONNACK rejected: %s (code %d)\n",
                return_code < 6 ? reasons[return_code] : "Unknown", return_code);
        return -1;
    }
    return 0;
}

/* ============================================================
 *  MQTT PUBLISHER -> THINGSBOARD (BATCH REUSE + TS + QOS 1)
 * ============================================================ */
static char *build_thingsboard_json(const TelemetryRecord *rec, int64_t now_ms) {
    cJSON *values = cJSON_CreateObject();
    if (!values) return NULL;

    cJSON_AddStringToObject(values, "node_id",    rec->node_id);
    cJSON_AddStringToObject(values, "message_id", rec->message_id);
    cJSON_AddStringToObject(values, "timestamp",  rec->timestamp);
    if (rec->has_temp) cJSON_AddNumberToObject(values, "temperature", rec->temperature_c);
    if (rec->has_hum)  cJSON_AddNumberToObject(values, "humidity",    rec->humidity_pct);
    if (rec->has_pm25) cJSON_AddNumberToObject(values, "pm25",        rec->pm25_ug_m3);
    if (rec->has_co2)  cJSON_AddNumberToObject(values, "co2",         rec->co2_ppm);

    if (rec->rx_epoch_ms > 0 && now_ms >= rec->rx_epoch_ms) {
        cJSON_AddNumberToObject(values, "gw_latency_ms", (double)(now_ms - rec->rx_epoch_ms));
    }

    int64_t ts_ms = rec->node_epoch_ms > 0 ? rec->node_epoch_ms : rec->rx_epoch_ms;
    char *json_str = NULL;

    if (ts_ms > 1577836800000LL) {
        /* Offset by (id % 1000) when sub-second is 0 so multi-node records in the same second never collide */
        if ((ts_ms % 1000LL) == 0) ts_ms += (rec->id % 1000);
        cJSON *envelope = cJSON_CreateObject();
        if (!envelope) { cJSON_Delete(values); return NULL; }
        cJSON_AddNumberToObject(envelope, "ts", (double)ts_ms);
        cJSON_AddItemToObject(envelope, "values", values);
        json_str = cJSON_PrintUnformatted(envelope);
        cJSON_Delete(envelope);
    } else {
        json_str = cJSON_PrintUnformatted(values);
        cJSON_Delete(values);
    }

    return json_str;
}

static int tb_publish_record_on_socket(int sock, uint16_t pkt_id, const TelemetryRecord *rec) {
    int64_t now_ms = get_epoch_ms();
    char *json_str = build_thingsboard_json(rec, now_ms);
    if (!json_str) return 0;

    uint8_t pkt[8192];
    int pkt_len = mqtt_build_publish_qos1(pkt, sizeof(pkt),
                                          g_tb_pub_topic,
                                          pkt_id,
                                          (const uint8_t *)json_str,
                                          (int)strlen(json_str));
    free(json_str);
    if (pkt_len <= 0) return 0;

    if (send_all(sock, pkt, pkt_len) < 0) {
        fprintf(stderr, "[FORWARDER] MQTT PUBLISH send failed\n");
        return 0;
    }

    /* Wait for PUBACK (type 4) */
    uint8_t ack_buf[64];
    int ack_len = 0;
    int type = mqtt_recv_packet(sock, ack_buf, sizeof(ack_buf), &ack_len);
    if (type != 4 || ack_len < 4) {
        fprintf(stderr, "[FORWARDER] Expected PUBACK (4), got type %d\n", type);
        return 0;
    }
    uint16_t ack_id = (uint16_t)((ack_buf[2] << 8) | ack_buf[3]);
    if (ack_id != pkt_id) {
        fprintf(stderr, "[FORWARDER] PUBACK id mismatch (expected %u, got %u)\n", pkt_id, ack_id);
        return 0;
    }

    printf("[FORWARDER] MQTT QoS1 -> ThingsBoard: node=%s msg=%s\n",
           rec->node_id, rec->message_id);
    return 1;
}

static volatile int g_clock_synced = 0;
static void sync_clock_via_sntp(void);

/* ============================================================
 *  STORE-AND-FORWARD THREAD
 * ============================================================ */
static void *store_and_forward_thread(void *arg) {
    (void)arg;
    printf("[FORWARDER] Store-and-Forward worker started.\n");
    printf("[FORWARDER] Target: MQTT -> %s:%d (topic: %s)\n",
           g_tb_host, g_tb_port, g_tb_pub_topic);

    uint16_t pub_pkt_id = 1;

    while (g_running) {
        int interval = g_snf_interval;
        for (int s = 0; s < interval && g_running; s++) sleep(1);
        if (!g_running) break;

        if (!g_clock_synced) sync_clock_via_sntp();

        pthread_mutex_lock(&g_lock);
        if (!g_cloud_online) {
            int pending_cnt = 0;
            for (int i = 0; i < g_record_count; i++) {
                if (g_records[i].status == STATUS_PENDING) pending_cnt++;
            }
            if (pending_cnt > 0) {
                printf("[FORWARDER] Cloud offline mode: %d record(s) buffered locally.\n", pending_cnt);
            }
            pthread_mutex_unlock(&g_lock);
            continue;
        }

        /* Check if anything is PENDING before opening a connection */
        int first_idx = -1;
        for (int i = 0; i < g_record_count; i++) {
            if (g_records[i].status == STATUS_PENDING) { first_idx = i; break; }
        }
        pthread_mutex_unlock(&g_lock);
        if (first_idx < 0) continue;

        /* Open ONE MQTT connection to drain all currently PENDING records */
        int sock = tcp_connect(g_tb_host, g_tb_fallback_ip, g_tb_port);
        if (sock < 0) continue;

        if (mqtt_do_connect(sock, g_tb_client_id, g_tb_token, NULL, 1) < 0) {
            fprintf(stderr, "[FORWARDER] ThingsBoard MQTT CONNECT failed.\n");
            close(sock);
            continue;
        }

        int drained = 0;
        int last_id_processed = 0;

        while (g_running) {
            pthread_mutex_lock(&g_lock);
            if (!g_cloud_online) {
                pthread_mutex_unlock(&g_lock);
                break;
            }

            TelemetryRecord snapshot;
            int found = 0;
            for (int i = 0; i < g_record_count; i++) {
                if (g_records[i].status == STATUS_PENDING && g_records[i].id > last_id_processed) {
                    snapshot = g_records[i];
                    found = 1;
                    break;
                }
            }
            pthread_mutex_unlock(&g_lock);

            if (!found) break;
            last_id_processed = snapshot.id;

            uint16_t pkt_id = pub_pkt_id++;
            if (pub_pkt_id == 0) pub_pkt_id = 1;

            int ok = tb_publish_record_on_socket(sock, pkt_id, &snapshot);

            pthread_mutex_lock(&g_lock);
            if (ok) {
                int idx = find_record_index_by_id(snapshot.id);
                if (idx >= 0) {
                    int64_t sent_ms = get_epoch_ms();
                    g_records[idx].status = STATUS_SENT;
                    get_iso8601_time(g_records[idx].sent_at, sizeof(g_records[idx].sent_at));
                    g_total_sent++;

                    NodeStat *ns = get_or_create_node_stat_locked(g_records[idx].node_id);
                    if (ns) ns->sent_count++;

                    if (g_records[idx].rx_epoch_ms > 0) {
                        record_latency_sample(&g_gw_latency, sent_ms - g_records[idx].rx_epoch_ms);
                    }
                    if (g_records[idx].node_epoch_ms > 0) {
                        record_latency_sample(&g_e2e_latency, sent_ms - g_records[idx].node_epoch_ms);
                    }
                }
                drained++;
                if ((drained % 100) == 0) save_storage_to_disk();
                pthread_mutex_unlock(&g_lock);
            } else {
                pthread_mutex_unlock(&g_lock);
                fprintf(stderr, "[FORWARDER] Publish interrupted; keeping remaining records buffered.\n");
                break;
            }
        }

        uint8_t disc[2];
        mqtt_build_disconnect(disc);
        send(sock, disc, 2, 0);
        close(sock);

        if (drained > 0) {
            pthread_mutex_lock(&g_lock);
            save_storage_to_disk();
            pthread_mutex_unlock(&g_lock);
            printf("[FORWARDER] Forwarded %d record(s) to ThingsBoard. Saved to disk.\n", drained);
        }
    }
    return NULL;
}

/* ============================================================
 *  MQTT SUBSCRIBER THREAD (EMQX) - POLL() + KEEPALIVE + QOS 1
 * ============================================================ */
static void process_mqtt_payload(const char *payload) {
    int is_new = 0, rec_id = 0;
    char node_id[32] = {0}, msg_id[64] = {0}, err_buf[128] = {0};

    int rc = ingest_json_payload(payload, &is_new, &rec_id,
                                 node_id, sizeof(node_id),
                                 msg_id,  sizeof(msg_id),
                                 err_buf, sizeof(err_buf));
    if (rc < 0) {
        fprintf(stderr, "[MQTT-SUB] Rejected payload (%s): %.100s\n", err_buf, payload);
        return;
    }

    if (is_new)
        printf("[MQTT-SUB] NEW record #%d from '%s' [msg=%s]\n", rec_id, node_id, msg_id);
    else
        printf("[MQTT-SUB] Duplicate ignored from '%s' [msg=%s]\n", node_id, msg_id);
}

static void *mqtt_subscriber_thread(void *arg) {
    (void)arg;
    printf("[MQTT-SUB] Subscriber thread started.\n");
    printf("[MQTT-SUB] Broker : %s:%d\n", g_emqx_host, g_emqx_port);
    printf("[MQTT-SUB] Topic  : %s\n",    g_emqx_topic);

    uint8_t *rx_buf = malloc(MQTT_RX_BUFSIZE);
    if (!rx_buf) {
        fprintf(stderr, "[MQTT-SUB] Out of memory! Cannot allocate receive buffer.\n");
        return NULL;
    }

    while (g_running) {
        g_mqtt_sub_connected = 0;

        int sock = tcp_connect(g_emqx_host, g_emqx_fallback_ip, g_emqx_port);
        if (sock < 0) {
            printf("[MQTT-SUB] Cannot connect. Retrying in 5s...\n");
            for (int s = 0; s < 5 && g_running; s++) sleep(1);
            continue;
        }

        /* 10s safety timeout for individual packet reads once poll() reports POLLIN */
        struct timeval tv_io = { .tv_sec = 10, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv_io, sizeof(tv_io));

        /* Clean Session = 0 with QoS 1 so broker queues messages during brief reconnects */
        if (mqtt_do_connect(sock, g_emqx_client_id, NULL, NULL, 0) < 0) {
            fprintf(stderr, "[MQTT-SUB] CONNECT failed. Retrying in 5s...\n");
            close(sock);
            for (int s = 0; s < 5 && g_running; s++) sleep(1);
            continue;
        }
        printf("[MQTT-SUB] Connected to EMQX broker OK.\n");

        uint8_t sub_pkt[256];
        int sub_len = mqtt_build_subscribe(sub_pkt, g_emqx_topic, 1, 1);
        if (send_all(sock, sub_pkt, sub_len) < 0) {
            close(sock);
            sleep(3);
            continue;
        }

        int pkt_len;
        int type = mqtt_recv_packet(sock, rx_buf, MQTT_RX_BUFSIZE, &pkt_len);
        if (type != 9 || pkt_len < 5) {
            fprintf(stderr, "[MQTT-SUB] Expected SUBACK (9), got %d. Retrying...\n", type);
            close(sock);
            sleep(3);
            continue;
        }
        if (rx_buf[4] == 0x80) {
            fprintf(stderr, "[MQTT-SUB] Subscription REJECTED by broker!\n");
            close(sock);
            for (int s = 0; s < 10 && g_running; s++) sleep(1);
            continue;
        }

        printf("[MQTT-SUB] Subscribed (QoS %d) to '%s'. Listening...\n",
               rx_buf[4], g_emqx_topic);
        g_mqtt_sub_connected = 1;

        time_t last_activity = time(NULL);
        time_t ping_sent_at  = 0;
        int    awaiting_ping = 0;

        /* ---- Non-blocking poll() receive & keepalive loop ---- */
        while (g_running) {
            time_t now = time(NULL);

            if (awaiting_ping && (now - ping_sent_at >= MQTT_PING_TIMEOUT_SEC)) {
                fprintf(stderr, "[MQTT-SUB] PINGRESP timeout (%ds), reconnecting...\n",
                        MQTT_PING_TIMEOUT_SEC);
                break;
            }

            if (!awaiting_ping && (now - last_activity >= MQTT_PING_INTERVAL_SEC)) {
                uint8_t ping[2];
                mqtt_build_pingreq(ping);
                if (send_all(sock, ping, 2) < 0) {
                    fprintf(stderr, "[MQTT-SUB] PINGREQ send failed\n");
                    break;
                }
                ping_sent_at  = now;
                awaiting_ping = 1;
            }

            struct pollfd pfd = { .fd = sock, .events = POLLIN, .revents = 0 };
            int pr = poll(&pfd, 1, 2000);
            if (pr < 0) {
                if (errno == EINTR) continue;
                fprintf(stderr, "[MQTT-SUB] poll error: %s\n", strerror(errno));
                break;
            }
            if (pr == 0) continue; /* Idle timeout -> loop around to check PINGREQ / g_running */

            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                fprintf(stderr, "[MQTT-SUB] Socket closed/error (revents=0x%x)\n", pfd.revents);
                break;
            }
            if (!(pfd.revents & POLLIN)) continue;

            int pkt_total;
            type = mqtt_recv_packet(sock, rx_buf, MQTT_RX_BUFSIZE, &pkt_total);

            if (type == -1) {
                fprintf(stderr, "[MQTT-SUB] Connection lost during packet read\n");
                break;
            }
            if (type == -2) {
                fprintf(stderr, "[MQTT-SUB] Oversized packet received and discarded\n");
                continue;
            }

            last_activity = time(NULL);

            if (type == 3) { /* PUBLISH */
                uint8_t pkt_flags = rx_buf[0];
                int qos = (pkt_flags & 0x06) >> 1;

                int var_start = 1;
                do { var_start++; } while (rx_buf[var_start - 1] & 0x80);

                uint8_t *vh       = rx_buf + var_start;
                int      vh_avail = pkt_total - var_start;
                if (vh_avail < 2) continue;

                int topic_len = (vh[0] << 8) | vh[1];
                int vh_idx = 2;
                if (vh_idx + topic_len > vh_avail) continue;

                char topic_str[256] = {0};
                int  cpy_len = topic_len < 255 ? topic_len : 255;
                memcpy(topic_str, vh + vh_idx, cpy_len);
                vh_idx += topic_len;

                if (qos > 0) {
                    if (vh_idx + 2 > vh_avail) continue;
                    uint16_t pub_pkt_id = (uint16_t)((vh[vh_idx] << 8) | vh[vh_idx + 1]);
                    vh_idx += 2;
                    if (qos == 1) {
                        uint8_t puback[4];
                        mqtt_build_puback(puback, pub_pkt_id);
                        send_all(sock, puback, 4);
                    }
                }

                int payload_len = vh_avail - vh_idx;
                if (payload_len > 0) {
                    char *payload_str = malloc(payload_len + 1);
                    if (payload_str) {
                        memcpy(payload_str, vh + vh_idx, payload_len);
                        payload_str[payload_len] = '\0';
                        printf("[MQTT-SUB] PUBLISH on '%s' (%d bytes)\n",
                               topic_str, payload_len);
                        process_mqtt_payload(payload_str);
                        free(payload_str);
                    }
                }
            } else if (type == 13) { /* PINGRESP */
                awaiting_ping = 0;
            } else {
                printf("[MQTT-SUB] Received packet type=%d, len=%d\n", type, pkt_total);
            }
        }

        g_mqtt_sub_connected = 0;
        close(sock);
        if (g_running) {
            pthread_mutex_lock(&g_lock);
            g_sub_reconnects++;
            pthread_mutex_unlock(&g_lock);
            printf("[MQTT-SUB] Disconnected. Reconnecting in 5s...\n");
            for (int s = 0; s < 5 && g_running; s++) sleep(1);
        }
    }

    free(rx_buf);
    return NULL;
}

/* ============================================================
 *  HTTP SERVER (port 8080)
 * ============================================================ */
static void send_http_response(int fd, int status,
                                const char *status_text, const char *body) {
    char header[512];
    int body_len = body ? (int)strlen(body) : 0;
    int hlen = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n\r\n",
        status, status_text, body_len);
    if (write(fd, header, hlen) < 0) return;
    if (body_len > 0 && write(fd, body, body_len) < 0) return;
}

static void handle_post_telemetry(int fd, const char *body) {
    int is_new = 0, rec_id = 0;
    char node_id[32] = {0}, msg_id[64] = {0}, err_buf[128] = {0};

    int rc = ingest_json_payload(body, &is_new, &rec_id,
                                 node_id, sizeof(node_id),
                                 msg_id,  sizeof(msg_id),
                                 err_buf, sizeof(err_buf));
    if (rc == -1) {
        char resp[256];
        snprintf(resp, sizeof(resp), "{\"status\":\"error\",\"message\":\"%s\"}", err_buf);
        send_http_response(fd, 400, "Bad Request", resp);
        return;
    }
    if (rc == -2) {
        send_http_response(fd, 507, "Insufficient Storage",
            "{\"status\":\"error\",\"message\":\"Gateway buffer full\"}");
        return;
    }

    char resp[256];
    if (is_new) {
        printf("[HTTP] Stored from '%s' [%s] -> record #%d\n", node_id, msg_id, rec_id);
        snprintf(resp, sizeof(resp),
                 "{\"status\":\"success\",\"action\":\"stored\",\"record_id\":%d}", rec_id);
        send_http_response(fd, 201, "Created", resp);
    } else {
        snprintf(resp, sizeof(resp),
                 "{\"status\":\"success\",\"action\":\"duplicate_ignored\",\"record_id\":%d}", rec_id);
        send_http_response(fd, 200, "OK", resp);
    }
}

static void add_latency_json(cJSON *parent, const char *key, const LatencyStat *ls) {
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddNumberToObject(obj, "samples", (double)ls->samples);
    if (ls->samples > 0) {
        cJSON_AddNumberToObject(obj, "min_ms",  (double)ls->min_ms);
        cJSON_AddNumberToObject(obj, "avg_ms",  (double)ls->sum_ms / (double)ls->samples);
        cJSON_AddNumberToObject(obj, "max_ms",  (double)ls->max_ms);
        cJSON_AddNumberToObject(obj, "last_ms", (double)ls->last_ms);
    } else {
        cJSON_AddNullToObject(obj, "min_ms");
        cJSON_AddNullToObject(obj, "avg_ms");
        cJSON_AddNullToObject(obj, "max_ms");
        cJSON_AddNullToObject(obj, "last_ms");
    }
    cJSON_AddItemToObject(parent, key, obj);
}

static double read_board_temp_c(void) {
    FILE *f = fopen("/sys/class/thermal/thermal_zone0/temp", "r");
    if (!f) return -999.0;
    long milli = 0;
    int ok = (fscanf(f, "%ld", &milli) == 1);
    fclose(f);
    if (!ok) return -999.0;
    return (double)milli / 1000.0;
}

static void handle_get_health(int fd) {
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        send_http_response(fd, 500, "Internal Server Error", "{\"error\":\"oom\"}");
        return;
    }

    double board_temp = read_board_temp_c();

    pthread_mutex_lock(&g_lock);
    int pending = 0, sent = 0;
    for (int i = 0; i < g_record_count; i++) {
        if      (g_records[i].status == STATUS_PENDING) pending++;
        else if (g_records[i].status == STATUS_SENT)    sent++;
    }
    long uptime = (long)(time(NULL) - g_start_time);

    cJSON_AddStringToObject(root, "gateway", "MYIR MYS-6ULX-IND (ARM i.MX6 C Gateway)");
    cJSON_AddStringToObject(root, "group",   "N06 - Do An 1 CE201 UIT");
    cJSON_AddStringToObject(root, "status",  "HEALTHY");
    cJSON_AddNumberToObject(root, "uptime_seconds", (double)uptime);
    if (board_temp > -100.0)
        cJSON_AddNumberToObject(root, "board_temp_c", board_temp);
    cJSON_AddBoolToObject(root, "cloud_online", g_cloud_online);
    cJSON_AddNumberToObject(root, "snf_interval_sec", g_snf_interval);

    cJSON *sub = cJSON_CreateObject();
    cJSON_AddBoolToObject(sub, "connected", g_mqtt_sub_connected);
    char broker_buf[160];
    snprintf(broker_buf, sizeof(broker_buf), "%s:%d", g_emqx_host, g_emqx_port);
    cJSON_AddStringToObject(sub, "broker", broker_buf);
    cJSON_AddStringToObject(sub, "topic",  g_emqx_topic);
    cJSON_AddNumberToObject(sub, "reconnects", (double)g_sub_reconnects);
    cJSON_AddItemToObject(root, "mqtt_subscriber", sub);

    cJSON *pub = cJSON_CreateObject();
    char tb_buf[160];
    snprintf(tb_buf, sizeof(tb_buf), "%s:%d", g_tb_host, g_tb_port);
    cJSON_AddStringToObject(pub, "host", tb_buf);
    cJSON_AddStringToObject(pub, "topic", g_tb_pub_topic);
    cJSON_AddStringToObject(pub, "protocol", "MQTT 3.1.1 QoS 1");
    cJSON_AddItemToObject(root, "mqtt_publisher", pub);

    cJSON *stor = cJSON_CreateObject();
    cJSON_AddNumberToObject(stor, "total_records",      g_record_count);
    cJSON_AddNumberToObject(stor, "pending_records",    pending);
    cJSON_AddNumberToObject(stor, "sent_records",       sent);
    cJSON_AddNumberToObject(stor, "capacity",           MAX_RECORDS);
    cJSON_AddNumberToObject(stor, "lifetime_received",  (double)g_total_received);
    cJSON_AddNumberToObject(stor, "lifetime_sent",      (double)g_total_sent);
    cJSON_AddNumberToObject(stor, "duplicates_ignored", (double)g_total_duplicates);
    cJSON_AddNumberToObject(stor, "invalid_rejected",   (double)g_total_invalid);
    cJSON_AddNumberToObject(stor, "evicted_sent",       (double)g_buffer_evicted_sent);
    cJSON_AddNumberToObject(stor, "dropped_full",       (double)g_buffer_dropped_full);
    double delivery_pct = g_total_received > 0
        ? (100.0 * (double)g_total_sent / (double)g_total_received)
        : 100.0;
    cJSON_AddNumberToObject(stor, "delivery_rate_pct", delivery_pct);

    uint64_t total_expected_seq = 0;
    uint64_t total_sent_with_seq = 0;
    for (int i = 0; i < g_node_count; i++) {
        if (g_nodes[i].has_seq_range && g_nodes[i].last_seq >= g_nodes[i].first_seq) {
            total_expected_seq += (g_nodes[i].last_seq - g_nodes[i].first_seq + 1);
            total_sent_with_seq += g_nodes[i].sent_count;
        }
    }
    if (total_expected_seq > 0) {
        double e2e_pct = 100.0 * (double)total_sent_with_seq / (double)total_expected_seq;
        if (e2e_pct > 100.0) e2e_pct = 100.0;
        cJSON_AddNumberToObject(stor, "expected_from_seq",     (double)total_expected_seq);
        cJSON_AddNumberToObject(stor, "e2e_delivery_rate_pct", e2e_pct);
    }
    cJSON_AddItemToObject(root, "storage", stor);

    cJSON *lat = cJSON_CreateObject();
    add_latency_json(lat, "end_to_end", &g_e2e_latency);
    add_latency_json(lat, "gateway_processing", &g_gw_latency);
    cJSON_AddItemToObject(root, "latency", lat);

    cJSON *nodes = cJSON_CreateArray();
    for (int i = 0; i < g_node_count; i++) {
        cJSON *n = cJSON_CreateObject();
        cJSON_AddStringToObject(n, "node_id", g_nodes[i].node_id);
        cJSON_AddNumberToObject(n, "received",   (double)g_nodes[i].received_count);
        cJSON_AddNumberToObject(n, "sent",       (double)g_nodes[i].sent_count);
        cJSON_AddNumberToObject(n, "duplicates", (double)g_nodes[i].duplicate_count);
        cJSON_AddStringToObject(n, "first_seen",       g_nodes[i].first_seen);
        cJSON_AddStringToObject(n, "last_seen",        g_nodes[i].last_seen);
        cJSON_AddStringToObject(n, "first_message_id", g_nodes[i].first_message_id);
        cJSON_AddStringToObject(n, "last_message_id",  g_nodes[i].last_message_id);
        if (g_nodes[i].has_seq_range && g_nodes[i].last_seq >= g_nodes[i].first_seq) {
            uint64_t exp = g_nodes[i].last_seq - g_nodes[i].first_seq + 1;
            double npct = exp > 0 ? (100.0 * (double)g_nodes[i].sent_count / (double)exp) : 100.0;
            if (npct > 100.0) npct = 100.0;
            cJSON_AddNumberToObject(n, "expected_from_seq",     (double)exp);
            cJSON_AddNumberToObject(n, "e2e_delivery_rate_pct", npct);
        }
        cJSON_AddItemToArray(nodes, n);
    }
    cJSON_AddItemToObject(root, "nodes", nodes);
    pthread_mutex_unlock(&g_lock);

    char *body = cJSON_Print(root);
    cJSON_Delete(root);
    if (!body) {
        send_http_response(fd, 500, "Internal Server Error", "{\"error\":\"oom\"}");
        return;
    }
    send_http_response(fd, 200, "OK", body);
    free(body);
}

static void append_m4_csv_snapshot(void) {
    double board_temp = read_board_temp_c();
    char utc_now[32];
    get_iso8601_time(utc_now, sizeof(utc_now));

    pthread_mutex_lock(&g_lock);
    int pending = 0;
    for (int i = 0; i < g_record_count; i++) {
        if (g_records[i].status == STATUS_PENDING) pending++;
    }
    long uptime = (long)(time(NULL) - g_start_time);
    double delivery_pct = g_total_received > 0
        ? (100.0 * (double)g_total_sent / (double)g_total_received) : 100.0;

    uint64_t total_exp = 0, total_sent_seq = 0;
    char nodes_buf[512] = {0};
    size_t npos = 0;
    for (int i = 0; i < g_node_count; i++) {
        if (g_nodes[i].has_seq_range && g_nodes[i].last_seq >= g_nodes[i].first_seq) {
            total_exp += (g_nodes[i].last_seq - g_nodes[i].first_seq + 1);
            total_sent_seq += g_nodes[i].sent_count;
        }
        if (npos < sizeof(nodes_buf) - 1) {
            int w = snprintf(nodes_buf + npos, sizeof(nodes_buf) - npos,
                             "%s%s:%llu/%llu", i > 0 ? ";" : "",
                             g_nodes[i].node_id,
                             (unsigned long long)g_nodes[i].sent_count,
                             (unsigned long long)g_nodes[i].received_count);
            if (w > 0) npos += (size_t)w;
        }
    }
    double e2e_pct = total_exp > 0 ? (100.0 * (double)total_sent_seq / (double)total_exp) : delivery_pct;
    if (e2e_pct > 100.0) e2e_pct = 100.0;

    double e2e_avg = g_e2e_latency.samples > 0
        ? ((double)g_e2e_latency.sum_ms / (double)g_e2e_latency.samples) : -1.0;
    int64_t e2e_max = g_e2e_latency.samples > 0 ? g_e2e_latency.max_ms : -1;
    double gw_avg = g_gw_latency.samples > 0
        ? ((double)g_gw_latency.sum_ms / (double)g_gw_latency.samples) : -1.0;

    int online = g_cloud_online;
    int sub_ok = g_mqtt_sub_connected;
    uint64_t reconns = g_sub_reconnects;
    uint64_t rx = g_total_received;
    uint64_t tx = g_total_sent;
    uint64_t dups = g_total_duplicates;
    pthread_mutex_unlock(&g_lock);

    FILE *check = fopen(M4_CSV_FILE, "r");
    int need_header = 1;
    if (check) {
        fseek(check, 0, SEEK_END);
        if (ftell(check) > 0) need_header = 0;
        fclose(check);
    }

    FILE *f = fopen(M4_CSV_FILE, "a");
    if (!f) return;
    if (need_header) {
        fprintf(f, "utc_time,uptime_s,board_temp_c,cloud_online,emqx_connected,emqx_reconnects,"
                   "pending_records,lifetime_received,lifetime_sent,duplicates_ignored,"
                   "delivery_rate_pct,e2e_delivery_rate_pct,e2e_avg_ms,e2e_max_ms,gw_avg_ms,nodes\n");
    }
    fprintf(f, "%s,%ld,%.2f,%s,%s,%llu,%d,%llu,%llu,%llu,%.3f,%.3f,%.1f,%lld,%.1f,\"%s\"\n",
            utc_now, uptime, board_temp > -100.0 ? board_temp : 0.0,
            online ? "true" : "false", sub_ok ? "true" : "false",
            (unsigned long long)reconns, pending,
            (unsigned long long)rx, (unsigned long long)tx, (unsigned long long)dups,
            delivery_pct, e2e_pct, e2e_avg, (long long)e2e_max, gw_avg, nodes_buf);
    fclose(f);
}

static void handle_get_m4_csv(int fd) {
    FILE *f = fopen(M4_CSV_FILE, "rb");
    if (!f) {
        send_http_response(fd, 404, "Not Found", "{\"error\":\"No CSV log yet\"}");
        return;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0) { fclose(f); send_http_response(fd, 500, "Error", "{\"error\":\"stat\"}"); return; }

    char hdr[512];
    int hlen = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/csv; charset=utf-8\r\n"
        "Content-Disposition: attachment; filename=\"m4_24h_board.csv\"\r\n"
        "Content-Length: %ld\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n\r\n", sz);
    if (write(fd, hdr, hlen) < 0) { fclose(f); return; }

    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (write(fd, buf, n) < 0) break;
    }
    fclose(f);
}

static void handle_control_reset_stats(int fd) {
    pthread_mutex_lock(&g_lock);
    g_record_count        = 0;
    g_next_id             = 1;
    g_node_count          = 0;
    g_total_received      = 0;
    g_total_sent          = 0;
    g_total_duplicates    = 0;
    g_total_invalid       = 0;
    g_buffer_evicted_sent = 0;
    g_buffer_dropped_full = 0;
    g_sub_reconnects      = 0;
    memset(&g_e2e_latency, 0, sizeof(g_e2e_latency));
    memset(&g_gw_latency,  0, sizeof(g_gw_latency));
    memset(g_nodes,        0, sizeof(g_nodes));
    g_start_time          = time(NULL);
    save_storage_to_disk();
    pthread_mutex_unlock(&g_lock);

    remove(M4_CSV_FILE);
    append_m4_csv_snapshot();
    printf(">>> [M4] Stats & CSV log reset for fresh long-run test <<<\n");
    send_http_response(fd, 200, "OK", "{\"status\":\"success\",\"message\":\"M4 stats and CSV reset\"}");
}

static void handle_control_cloud(int fd, const char *body) {
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_http_response(fd, 400, "Bad Request", "{\"status\":\"error\"}");
        return;
    }
    cJSON *on = cJSON_GetObjectItem(root, "mock_online");
    if (on && cJSON_IsBool(on)) {
        pthread_mutex_lock(&g_lock);
        g_cloud_online = cJSON_IsTrue(on);
        int state = g_cloud_online;
        pthread_mutex_unlock(&g_lock);
        printf(">>> [CLOUD SIMULATION] Mode: %s <<<\n", state ? "ONLINE" : "OFFLINE");
        char resp[64];
        snprintf(resp, sizeof(resp),
                 "{\"status\":\"success\",\"cloud_online\":%s}", state ? "true" : "false");
        send_http_response(fd, 200, "OK", resp);
    } else {
        send_http_response(fd, 400, "Bad Request",
            "{\"status\":\"error\",\"message\":\"Need: {\\\"mock_online\\\": true|false}\"}");
    }
    cJSON_Delete(root);
}

static void handle_control_config(int fd, const char *body) {
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_http_response(fd, 400, "Bad Request", "{\"status\":\"error\"}");
        return;
    }
    cJSON *iv = cJSON_GetObjectItem(root, "snf_interval_sec");
    if (iv && cJSON_IsNumber(iv)) {
        int val = (int)iv->valuedouble;
        if (val < 1 || val > 3600) {
            cJSON_Delete(root);
            send_http_response(fd, 400, "Bad Request",
                "{\"status\":\"error\",\"message\":\"snf_interval_sec must be 1..3600\"}");
            return;
        }
        pthread_mutex_lock(&g_lock);
        g_snf_interval = val;
        pthread_mutex_unlock(&g_lock);
        printf(">>> [CONFIG] Updated snf_interval_sec = %d <<<\n", val);
        char resp[96];
        snprintf(resp, sizeof(resp),
                 "{\"status\":\"success\",\"snf_interval_sec\":%d}", val);
        send_http_response(fd, 200, "OK", resp);
    } else {
        send_http_response(fd, 400, "Bad Request",
            "{\"status\":\"error\",\"message\":\"Need: {\\\"snf_interval_sec\\\": <1..3600>}\"}");
    }
    cJSON_Delete(root);
}

static void handle_client(int fd) {
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    char buffer[BUFFER_SIZE];
    int total = 0;
    char *header_end = NULL;
    int content_length = 0;

    while (total < (int)sizeof(buffer) - 1) {
        int r = (int)read(fd, buffer + total, sizeof(buffer) - 1 - total);
        if (r <= 0) break;
        total += r;
        buffer[total] = '\0';

        if (!header_end) {
            header_end = strstr(buffer, "\r\n\r\n");
            if (header_end) {
                const char *cl = strcasestr(buffer, "\r\nContent-Length:");
                if (cl && cl < header_end) {
                    content_length = atoi(cl + 17);
                    if (content_length < 0) content_length = 0;
                }
            }
        }
        if (header_end) {
            int body_have = total - (int)((header_end + 4) - buffer);
            if (body_have >= content_length) break;
        }
    }

    if (total <= 0) { close(fd); return; }

    char method[16] = {0}, path[128] = {0};
    sscanf(buffer, "%15s %127s", method, path);
    const char *body = header_end ? (header_end + 4) : "";

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/v1/telemetry") == 0)
        handle_post_telemetry(fd, body);
    else if (strcmp(method, "GET") == 0 &&
             (strcmp(path, "/api/v1/health") == 0 || strcmp(path, "/") == 0))
        handle_get_health(fd);
    else if (strcmp(method, "GET") == 0 && strcmp(path, "/api/v1/m4/csv") == 0)
        handle_get_m4_csv(fd);
    else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/v1/control/cloud") == 0)
        handle_control_cloud(fd, body);
    else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/v1/control/config") == 0)
        handle_control_config(fd, body);
    else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/v1/control/reset_stats") == 0)
        handle_control_reset_stats(fd);
    else
        send_http_response(fd, 404, "Not Found", "{\"error\":\"Not Found\"}");

    close(fd);
}

/* ============================================================
 *  SIGNAL HANDLER & MAIN
 * ============================================================ */
static void sig_handler(int sig) {
    (void)sig;
    g_running = 0;
}

static void sync_clock_via_sntp(void) {
    if (g_clock_synced) return;

    const char *ntp_ips[] = { "216.239.35.0", "162.159.200.1", "129.6.15.28" };
    for (int i = 0; i < 3; i++) {
        int sock = socket(AF_INET, SOCK_DGRAM, 0);
        if (sock < 0) continue;

        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port   = htons(123);
        inet_pton(AF_INET, ntp_ips[i], &addr.sin_addr);

        uint8_t pkt[48];
        memset(pkt, 0, sizeof(pkt));
        pkt[0] = 0x1B; /* LI=0, VN=3, Mode=3 (Client) */

        if (sendto(sock, pkt, sizeof(pkt), 0, (struct sockaddr *)&addr, sizeof(addr)) == 48 &&
            recvfrom(sock, pkt, sizeof(pkt), 0, NULL, NULL) >= 48) {
            uint32_t ntp_sec = ((uint32_t)pkt[40] << 24) |
                               ((uint32_t)pkt[41] << 16) |
                               ((uint32_t)pkt[42] <<  8) |
                               ((uint32_t)pkt[43]);
            if (ntp_sec > 2208988800U) {
                time_t old_now = time(NULL);
                struct timeval now_tv;
                now_tv.tv_sec  = (time_t)(ntp_sec - 2208988800U);
                now_tv.tv_usec = 0;
                if (settimeofday(&now_tv, NULL) == 0) {
                    g_clock_synced = 1;
                    if (g_start_time > 0) g_start_time += (now_tv.tv_sec - old_now);
                    char tbuf[32];
                    get_iso8601_time(tbuf, sizeof(tbuf));
                    printf("[TIME] Synced clock via SNTP (%s): %s\n", ntp_ips[i], tbuf);
                    close(sock);
                    return;
                }
            }
        }
        close(sock);
    }
    printf("[TIME] Warning: SNTP sync failed (offline?), will retry when online.\n");
}

int main(int argc, char *argv[]) {
    int port = HTTP_PORT;
    if (argc >= 2) {
        port = atoi(argv[1]);
        if (port <= 0) port = HTTP_PORT;
    }

    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT,  sig_handler);
    signal(SIGTERM, sig_handler);

    sync_clock_via_sntp();
    g_start_time = time(NULL);

    load_config();

    printf("============================================================\n");
    printf("  MYIR MYS-6ULX-IND Embedded C Gateway (Do An 1 N06 - M4)\n");
    printf("  MQTT Subscribe : %s:%d\n", g_emqx_host, g_emqx_port);
    printf("  MQTT Topic     : %s\n",    g_emqx_topic);
    printf("  MQTT Publish   : %s:%d  (topic: %s)\n",
           g_tb_host, g_tb_port, g_tb_pub_topic);
    printf("  HTTP Server    : 0.0.0.0:%d\n", port);
    printf("  Buffer size    : %d records max\n", MAX_RECORDS);
    printf("============================================================\n");

    pthread_mutex_lock(&g_lock);
    load_storage_from_disk();
    pthread_mutex_unlock(&g_lock);

    pthread_t snf_thread;
    if (pthread_create(&snf_thread, NULL, store_and_forward_thread, NULL) != 0) {
        perror("pthread_create store_and_forward");
        return 1;
    }

    pthread_t mqtt_thread;
    if (pthread_create(&mqtt_thread, NULL, mqtt_subscriber_thread, NULL) != 0) {
        perror("pthread_create mqtt_subscriber");
        return 1;
    }

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) { perror("socket"); return 1; }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port        = htons(port);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind"); close(server_fd); return 1;
    }
    if (listen(server_fd, 20) < 0) {
        perror("listen"); close(server_fd); return 1;
    }

    printf("[HTTP] Listening on http://0.0.0.0:%d\n", port);
    printf("[INFO] Ready. On-board M4 CSV logging every %ds -> %s\n",
           M4_CSV_INTERVAL_SEC, M4_CSV_FILE);

    time_t last_csv_log = time(NULL);
    append_m4_csv_snapshot();

    while (g_running) {
        time_t now_loop = time(NULL);
        if (now_loop - last_csv_log >= M4_CSV_INTERVAL_SEC) {
            append_m4_csv_snapshot();
            last_csv_log = now_loop;
        }

        struct pollfd pfd = { .fd = server_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, 1000);
        if (pr <= 0) continue;

        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);
        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &client_len);
        if (client_fd < 0) {
            if (!g_running) break;
            continue;
        }
        handle_client(client_fd);
    }

    close(server_fd);
    pthread_join(snf_thread, NULL);
    pthread_join(mqtt_thread, NULL);

    append_m4_csv_snapshot();
    printf("\n[GATEWAY] Shutting down (signal received)...\n");
    pthread_mutex_lock(&g_lock);
    save_storage_to_disk();
    pthread_mutex_unlock(&g_lock);
    printf("[GATEWAY] State saved. Goodbye.\n");
    return 0;
}
