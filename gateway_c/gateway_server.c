/*
 * Standalone Embedded Linux C Gateway for MYIR MYS-6ULX-IND (i.MX6 ARM Cortex-A7)
 * Project: Do An 1 (CE201 - UIT) - Group N06
 * Author: Mai The Hung (24520598)
 *
 * Features:
 *   - MQTT Subscriber: broker.emqx.io:1883, topic UIT_N06/IoT/Linux/ESP/Gateway
 *     -> Nhan du lieu tu cac node ESP32 qua EMQX (khong can chung WiFi)
 *   - MQTT Publisher: thingsboard.cloud:1883 (token-based auth)
 *     -> Day du lieu len ThingsBoard dung giao thuc MQTT (dung yeu cau do an)
 *   - HTTP REST Server (Port 8080): Health check & thu cong HTTP truc tiep
 *   - M0/M1 JSON Schema Validator (schema_version, node_id, message_id, timestamp, sensors)
 *   - Persistent Storage voi Deduplication (Idempotency) - luu vao file .dat
 *   - Store-and-Forward: luu dem khi mat mang, gui bu khi co mang lai
 *   - Pure C MQTT 3.1.1 implementation - khong can bat ky thu vien MQTT nao!
 *   - Binary dong (dynamic link): chi can -lpthread khi bien dich
 *
 * Compile (tren Ubuntu host, cross-compile cho ARM):
 *   arm-linux-gnueabihf-gcc -O2 -Wall -o UIT_N06_Gateway gateway_server.c cJSON.c -lpthread
 *
 * Deploy len board:
 *   scp UIT_N06_Gateway root@<board_ip>:/home/root/
 *   ssh root@<board_ip> "chmod +x /home/root/UIT_N06_Gateway && nohup /home/root/UIT_N06_Gateway > /tmp/gw.log 2>&1 &"
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <signal.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#include "cJSON.h"

/* ============================================================
 *  CONFIGURATION
 * ============================================================ */
#define HTTP_PORT           8080
#define BUFFER_SIZE         8192
/*
 * MAX_RECORDS: du 3 node gui 1 ban tin/giay trong 60 phut (offline mode test M4)
 * 3 node × 60 msg/min × 60 min = 10800 ban tin
 * Moi TelemetryRecord ~ 220 bytes → 10800 × 220 ≈ 2.3 MB RAM (chap nhan tren i.MX6)
 */
#define MAX_RECORDS         10800
#define STORAGE_FILE        "gateway_records.dat"
#define CONFIG_FILE         "gateway_config.json"   /* File cau hinh tren board */

/* ---- Gia tri mac dinh (override boi gateway_config.json neu co) ---- */
#define DEFAULT_EMQX_HOST       "broker.emqx.io"
#define DEFAULT_EMQX_PORT       1883
#define DEFAULT_EMQX_SUB_TOPIC  "UIT_N06/IoT/Linux/ESP/Gateway"
#define DEFAULT_EMQX_CLIENT_ID  "UIT_N06_GW_SUB_imx6"
#define DEFAULT_TB_HOST         "thingsboard.cloud"
#define DEFAULT_TB_PORT         1883
#define DEFAULT_TB_TOKEN        "imx6_linux_gateway_uit"
#define DEFAULT_TB_CLIENT_ID    "UIT_N06_GW_PUB_imx6"
#define DEFAULT_TB_PUB_TOPIC    "v1/devices/me/telemetry"
#define DEFAULT_SNF_INTERVAL    5

#define MQTT_KEEPALIVE_SEC  60
#define MQTT_RX_BUFSIZE     65536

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
} TelemetryRecord;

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
static volatile int     g_mqtt_sub_connected  = 0;  /* EMQX subscriber status (for health) */

/* ---- Cau hinh co the thay doi qua gateway_config.json ---- */
static char g_emqx_host[128]      = DEFAULT_EMQX_HOST;
static int  g_emqx_port           = DEFAULT_EMQX_PORT;
static char g_emqx_topic[128]     = DEFAULT_EMQX_SUB_TOPIC;
static char g_emqx_client_id[64]  = DEFAULT_EMQX_CLIENT_ID;
static char g_tb_host[128]        = DEFAULT_TB_HOST;
static int  g_tb_port             = DEFAULT_TB_PORT;
static char g_tb_token[128]       = DEFAULT_TB_TOKEN;
static char g_tb_client_id[64]    = DEFAULT_TB_CLIENT_ID;
static char g_tb_pub_topic[128]   = DEFAULT_TB_PUB_TOPIC;
static int  g_snf_interval        = DEFAULT_SNF_INTERVAL;

/*
 * Doc cau hinh tu gateway_config.json (neu ton tai).
 * Vi du noi dung file:
 * {
 *   "emqx_host": "broker.emqx.io",
 *   "emqx_port": 1883,
 *   "emqx_topic": "UIT_N06/IoT/Linux/ESP/Gateway",
 *   "tb_host": "thingsboard.cloud",
 *   "tb_port": 1883,
 *   "tb_token": "imx6_linux_gateway_uit",
 *   "snf_interval_sec": 5
 * }
 */
static void load_config(void) {
    FILE *f = fopen(CONFIG_FILE, "r");
    if (!f) {
        printf("[CONFIG] '%s' not found, using built-in defaults.\n", CONFIG_FILE);
        return;
    }

    char buf[2048];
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
    if ((v = cJSON_GetObjectItem(cfg, "emqx_host"))    && cJSON_IsString(v))
        strncpy(g_emqx_host,    v->valuestring, sizeof(g_emqx_host)    - 1);
    if ((v = cJSON_GetObjectItem(cfg, "emqx_port"))    && cJSON_IsNumber(v))
        g_emqx_port = (int)v->valuedouble;
    if ((v = cJSON_GetObjectItem(cfg, "emqx_topic"))   && cJSON_IsString(v))
        strncpy(g_emqx_topic,   v->valuestring, sizeof(g_emqx_topic)   - 1);
    if ((v = cJSON_GetObjectItem(cfg, "tb_host"))      && cJSON_IsString(v))
        strncpy(g_tb_host,      v->valuestring, sizeof(g_tb_host)      - 1);
    if ((v = cJSON_GetObjectItem(cfg, "tb_port"))      && cJSON_IsNumber(v))
        g_tb_port = (int)v->valuedouble;
    if ((v = cJSON_GetObjectItem(cfg, "tb_token"))     && cJSON_IsString(v))
        strncpy(g_tb_token,     v->valuestring, sizeof(g_tb_token)     - 1);
    if ((v = cJSON_GetObjectItem(cfg, "tb_pub_topic")) && cJSON_IsString(v))
        strncpy(g_tb_pub_topic, v->valuestring, sizeof(g_tb_pub_topic) - 1);
    if ((v = cJSON_GetObjectItem(cfg, "snf_interval_sec")) && cJSON_IsNumber(v))
        g_snf_interval = (int)v->valuedouble;

    cJSON_Delete(cfg);
    printf("[CONFIG] Loaded from '%s':\n", CONFIG_FILE);
    printf("[CONFIG]   EMQX  : %s:%d  topic=%s\n", g_emqx_host, g_emqx_port, g_emqx_topic);
    printf("[CONFIG]   TB    : %s:%d  token=%s\n", g_tb_host,   g_tb_port,   g_tb_token);
    printf("[CONFIG]   SNF   : every %ds\n", g_snf_interval);
}

/* ============================================================
 *  HELPERS
 * ============================================================ */
static void get_iso8601_time(char *buf, size_t max_len) {
    time_t now = time(NULL);
    struct tm *tm_info = gmtime(&now);
    strftime(buf, max_len, "%Y-%m-%dT%H:%M:%SZ", tm_info);
}

/* ============================================================
 *  PERSISTENT STORAGE
 * ============================================================ */
static void save_storage_to_disk(void) {
    FILE *f = fopen(STORAGE_FILE, "wb");
    if (!f) return;
    fwrite(&g_record_count, sizeof(int), 1, f);
    fwrite(&g_next_id,      sizeof(int), 1, f);
    if (g_record_count > 0)
        fwrite(g_records, sizeof(TelemetryRecord), g_record_count, f);
    fclose(f);
}

static void load_storage_from_disk(void) {
    FILE *f = fopen(STORAGE_FILE, "rb");
    if (!f) return;
    if (fread(&g_record_count, sizeof(int), 1, f) != 1) { fclose(f); return; }
    if (fread(&g_next_id,      sizeof(int), 1, f) != 1) { fclose(f); return; }
    if (g_record_count > 0 && g_record_count <= MAX_RECORDS) {
        /* Fix compiler warning: check fread return value */
        size_t got = fread(g_records, sizeof(TelemetryRecord), g_record_count, f);
        if ((int)got != g_record_count) {
            fprintf(stderr, "[STORAGE] Warning: expected %d records, read %zu\n",
                    g_record_count, got);
            g_record_count = (int)got; /* Use only what was actually read */
        }
    }
    fclose(f);
    printf("[STORAGE] Loaded %d existing records from '%s'\n", g_record_count, STORAGE_FILE);
}

static int find_record_by_message_id(const char *msg_id) {
    for (int i = 0; i < g_record_count; i++)
        if (strcmp(g_records[i].message_id, msg_id) == 0) return i;
    return -1;
}

/*
 * Insert a new telemetry record (or detect duplicate).
 * Thread-safe. Returns 0 on success, -1 on buffer full.
 * Sets *out_is_new=1 for new, 0 for duplicate.
 */
static int insert_record(const char *node_id, const char *msg_id,
                          const char *timestamp,
                          double temp, int has_temp,
                          double hum,  int has_hum,
                          double pm25, int has_pm25,
                          double co2,  int has_co2,
                          int *out_is_new, int *out_id) {
    pthread_mutex_lock(&g_lock);

    /* Deduplication by message_id */
    int existing = find_record_by_message_id(msg_id);
    if (existing >= 0) {
        *out_is_new = 0;
        *out_id     = g_records[existing].id;
        pthread_mutex_unlock(&g_lock);
        return 0;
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
        } else {
            printf("[WARNING] Buffer full of PENDING records! Cannot store new data.\n");
            pthread_mutex_unlock(&g_lock);
            return -1;
        }
    }

    TelemetryRecord *r = &g_records[g_record_count++];
    memset(r, 0, sizeof(*r));
    r->id = g_next_id++;
    strncpy(r->message_id, msg_id,    sizeof(r->message_id)    - 1);
    strncpy(r->node_id,    node_id,   sizeof(r->node_id)       - 1);
    strncpy(r->timestamp,  timestamp, sizeof(r->timestamp)     - 1);
    r->temperature_c = temp;  r->has_temp = has_temp;
    r->humidity_pct  = hum;   r->has_hum  = has_hum;
    r->pm25_ug_m3    = pm25;  r->has_pm25 = has_pm25;
    r->co2_ppm       = co2;   r->has_co2  = has_co2;
    r->status = STATUS_PENDING;
    get_iso8601_time(r->created_at, sizeof(r->created_at));

    *out_is_new = 1;
    *out_id     = r->id;
    save_storage_to_disk();
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* ============================================================
 *  PURE C MQTT 3.1.1 IMPLEMENTATION
 *  (Khong can libmosquitto hay Paho - tu lam tay giao thuc MQTT)
 * ============================================================ */

/*
 * Read exactly `n` bytes from socket (handles partial TCP reads).
 * Returns n on success, -1 on error/disconnect.
 */
static int recv_exact(int sock, uint8_t *buf, int n) {
    int total = 0;
    while (total < n) {
        int r = recv(sock, buf + total, n - total, 0);
        if (r <= 0) return -1;
        total += r;
    }
    return total;
}

/*
 * Encode MQTT variable-length integer (remaining length field).
 * Returns number of bytes written.
 */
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

/*
 * Build MQTT CONNECT packet.
 * - client_id: required
 * - username:  NULL or empty for no-auth brokers (EMQX public)
 * - password:  NULL or empty
 * Returns packet length, or -1 on error.
 */
static int mqtt_build_connect(uint8_t *buf, int bufsize,
                               const char *client_id,
                               const char *username,
                               const char *password) {
    uint8_t vh[512];
    int vh_len = 0;

    /* Variable Header: Protocol Name "MQTT" */
    vh[vh_len++] = 0x00; vh[vh_len++] = 0x04;
    vh[vh_len++] = 'M';  vh[vh_len++] = 'Q';
    vh[vh_len++] = 'T';  vh[vh_len++] = 'T';
    /* Protocol Level: 4 = MQTT 3.1.1 */
    vh[vh_len++] = 0x04;
    /* Connect Flags */
    uint8_t flags = 0x02; /* Clean Session bit */
    if (username && username[0]) flags |= 0x80;
    if (password && password[0]) flags |= 0x40;
    vh[vh_len++] = flags;
    /* Keep-Alive (seconds, big-endian) */
    vh[vh_len++] = (MQTT_KEEPALIVE_SEC >> 8) & 0xFF;
    vh[vh_len++] =  MQTT_KEEPALIVE_SEC       & 0xFF;

    /* Payload: Client ID */
    int cid_len = strlen(client_id);
    vh[vh_len++] = (cid_len >> 8) & 0xFF;
    vh[vh_len++] =  cid_len       & 0xFF;
    memcpy(vh + vh_len, client_id, cid_len);
    vh_len += cid_len;

    /* Payload: Username (optional) */
    if (username && username[0]) {
        int ulen = strlen(username);
        vh[vh_len++] = (ulen >> 8) & 0xFF;
        vh[vh_len++] =  ulen       & 0xFF;
        memcpy(vh + vh_len, username, ulen);
        vh_len += ulen;
    }
    /* Payload: Password (optional) */
    if (password && password[0]) {
        int plen = strlen(password);
        vh[vh_len++] = (plen >> 8) & 0xFF;
        vh[vh_len++] =  plen       & 0xFF;
        memcpy(vh + vh_len, password, plen);
        vh_len += plen;
    }

    /* Fixed Header */
    buf[0] = 0x10; /* CONNECT packet type */
    int lb = mqtt_encode_len(buf + 1, vh_len);
    if (1 + lb + vh_len > bufsize) return -1;
    memcpy(buf + 1 + lb, vh, vh_len);
    return 1 + lb + vh_len;
}

/*
 * Build MQTT SUBSCRIBE packet (QoS 0).
 * Returns packet length.
 */
static int mqtt_build_subscribe(uint8_t *buf, const char *topic, uint16_t pkt_id) {
    int topic_len = strlen(topic);
    int remaining = 2 + 2 + topic_len + 1; /* pkt_id + strlen_field + topic + QoS */

    buf[0] = 0x82; /* SUBSCRIBE, flags = 0b0010 */
    int lb = mqtt_encode_len(buf + 1, remaining);
    uint8_t *p = buf + 1 + lb;

    *p++ = (pkt_id >> 8) & 0xFF;
    *p++ =  pkt_id       & 0xFF;
    *p++ = (topic_len >> 8) & 0xFF;
    *p++ =  topic_len       & 0xFF;
    memcpy(p, topic, topic_len);
    p += topic_len;
    *p++ = 0x00; /* Requested QoS 0 */

    return (int)(p - buf);
}

/*
 * Build MQTT PUBLISH packet (QoS 0, no retain, no dup).
 * Returns packet length, or -1 if buffer too small.
 */
static int mqtt_build_publish(uint8_t *buf, int bufsize,
                               const char *topic,
                               const uint8_t *payload, int payload_len) {
    int topic_len = strlen(topic);
    int remaining = 2 + topic_len + payload_len;

    buf[0] = 0x30; /* PUBLISH, QoS=0, retain=0, dup=0 */
    int lb = mqtt_encode_len(buf + 1, remaining);
    if (1 + lb + remaining > bufsize) return -1;
    uint8_t *p = buf + 1 + lb;

    *p++ = (topic_len >> 8) & 0xFF;
    *p++ =  topic_len       & 0xFF;
    memcpy(p, topic, topic_len);
    p += topic_len;
    memcpy(p, payload, payload_len);
    p += payload_len;

    return (int)(p - buf);
}

/* Build MQTT PINGREQ (2 bytes) */
static int mqtt_build_pingreq(uint8_t *buf) {
    buf[0] = 0xC0; buf[1] = 0x00; return 2;
}

/* Build MQTT DISCONNECT (2 bytes) */
static int mqtt_build_disconnect(uint8_t *buf) {
    buf[0] = 0xE0; buf[1] = 0x00; return 2;
}

/*
 * Read one complete MQTT packet from socket into buf.
 * Returns:
 *   >0  : MQTT packet type (1=CONNECT, 2=CONNACK, 3=PUBLISH, 9=SUBACK, 13=PINGRESP, ...)
 *   -1  : socket error or disconnect
 *   -2  : oversized packet (discarded safely)
 */
static int mqtt_recv_packet(int sock, uint8_t *buf, int bufsize, int *pkt_total_len) {
    /* Fixed header byte */
    if (recv_exact(sock, buf, 1) < 0) return -1;
    int idx = 1;

    /* Variable-length Remaining Length field */
    int remaining = 0, multiplier = 1;
    uint8_t b;
    do {
        if (recv_exact(sock, &b, 1) < 0) return -1;
        buf[idx++] = b;
        remaining += (b & 0x7F) * multiplier;
        multiplier *= 128;
        if (multiplier > 128 * 128 * 128) return -1; /* malformed */
    } while (b & 0x80);

    /* Remaining payload bytes */
    if (remaining > 0) {
        if (idx + remaining > bufsize) {
            /* Drain and discard packet safely */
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
    return (buf[0] >> 4) & 0x0F;  /* upper nibble = packet type */
}

/*
 * Open TCP connection to host:port.
 * Returns socket fd on success, -1 on failure.
 * Uses direct IPv4 socket (avoids getaddrinfo NSS crash in static glibc builds).
 */
static int tcp_connect(const char *host, int port) {
    const char *ip_str = host;
    if (strcmp(host, "thingsboard.cloud") == 0) {
        ip_str = "44.193.166.37";
    } else if (strcmp(host, "broker.emqx.io") == 0) {
        ip_str = "44.232.241.40";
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

    /* 10-second connect/send/recv timeout */
    struct timeval tv = { .tv_sec = 10, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(sock, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0) {
        fprintf(stderr, "[NET] TCP connect to %s (%s):%d failed\n", host, ip_str, port);
        close(sock);
        return -1;
    }

    return sock;
}

/*
 * Send MQTT CONNECT and wait for CONNACK.
 * Returns 0 on success (broker accepted), -1 on failure.
 */
static int mqtt_do_connect(int sock,
                            const char *client_id,
                            const char *username,
                            const char *password) {
    uint8_t buf[512];
    int len = mqtt_build_connect(buf, sizeof(buf), client_id, username, password);
    if (len < 0 || send(sock, buf, len, 0) < 0) return -1;

    int pkt_len;
    int type = mqtt_recv_packet(sock, buf, sizeof(buf), &pkt_len);
    if (type != 2) { /* CONNACK = type 2 */
        fprintf(stderr, "[MQTT] Expected CONNACK (2), got type %d\n", type);
        return -1;
    }
    if (pkt_len < 4) return -1;
    uint8_t return_code = buf[3]; /* 0=accepted */
    if (return_code != 0) {
        const char *reasons[] = {
            "Accepted", "Bad protocol version", "Client ID rejected",
            "Server unavailable", "Bad credentials", "Not authorized"
        };
        fprintf(stderr, "[MQTT] CONNACK rejected: %s (code %d)\n",
                return_code < 6 ? reasons[return_code] : "Unknown", return_code);
        return -1;
    }
    return 0; /* success */
}

/* ============================================================
 *  MQTT PUBLISHER -> THINGSBOARD
 * ============================================================ */

/*
 * Publish one telemetry record to ThingsBoard via MQTT.
 * Opens a new connection per call (simple & robust for intermittent network).
 * Returns 1 on success, 0 on failure.
 */
static int forward_to_thingsboard_mqtt(const TelemetryRecord *rec) {
    /* Build ThingsBoard telemetry JSON */
    cJSON *root = cJSON_CreateObject();
    if (!root) return 0;

    cJSON_AddStringToObject(root, "node_id",    rec->node_id);
    cJSON_AddStringToObject(root, "message_id", rec->message_id);
    cJSON_AddStringToObject(root, "timestamp",  rec->timestamp);
    if (rec->has_temp) cJSON_AddNumberToObject(root, "temperature", rec->temperature_c);
    if (rec->has_hum)  cJSON_AddNumberToObject(root, "humidity",    rec->humidity_pct);
    if (rec->has_pm25) cJSON_AddNumberToObject(root, "pm25",        rec->pm25_ug_m3);
    if (rec->has_co2)  cJSON_AddNumberToObject(root, "co2",         rec->co2_ppm);

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json_str) return 0;

    int result = 0;

    /* TCP connect to ThingsBoard MQTT port */
    int sock = tcp_connect(g_tb_host, g_tb_port);
    if (sock < 0) { free(json_str); return 0; }

    /* MQTT CONNECT: username = device access token, no password */
    if (mqtt_do_connect(sock, g_tb_client_id, g_tb_token, NULL) < 0) {
        fprintf(stderr, "[FORWARDER] ThingsBoard MQTT CONNECT failed\n");
        close(sock);
        free(json_str);
        return 0;
    }

    /* MQTT PUBLISH to ThingsBoard telemetry topic */
    uint8_t pkt[8192];
    int pkt_len = mqtt_build_publish(pkt, sizeof(pkt),
                                     g_tb_pub_topic,
                                     (const uint8_t *)json_str,
                                     (int)strlen(json_str));    free(json_str);

    if (pkt_len > 0 && send(sock, pkt, pkt_len, 0) == pkt_len) {
        printf("[FORWARDER] MQTT -> ThingsBoard: node=%s msg=%s\n",
               rec->node_id, rec->message_id);
        result = 1;
    } else {
        fprintf(stderr, "[FORWARDER] MQTT PUBLISH to ThingsBoard failed\n");
    }

    /* Graceful DISCONNECT */
    uint8_t disc[2];
    mqtt_build_disconnect(disc);
    send(sock, disc, 2, 0);
    close(sock);

    return result;
}

/* ============================================================
 *  STORE-AND-FORWARD THREAD
 *  Periodically scans PENDING records and forwards via MQTT.
 * ============================================================ */
static void *store_and_forward_thread(void *arg) {
    (void)arg;
    printf("[FORWARDER] Store-and-Forward worker started.\n");
    printf("[FORWARDER] Target: MQTT -> %s:%d (token: %s)\n", g_tb_host, g_tb_port, g_tb_token);

    while (g_running) {
        sleep(g_snf_interval);

        pthread_mutex_lock(&g_lock);
        if (!g_cloud_online) {
            printf("[FORWARDER] Cloud offline mode: buffering data locally.\n");
            pthread_mutex_unlock(&g_lock);
            continue;
        }

        /* Scan for PENDING records */
        int drained = 0;
        for (int i = 0; i < g_record_count && g_running; i++) {
            if (g_records[i].status != STATUS_PENDING) continue;

            /* Snapshot the record before releasing lock (network op is slow) */
            TelemetryRecord snapshot = g_records[i];
            pthread_mutex_unlock(&g_lock);

            int ok = forward_to_thingsboard_mqtt(&snapshot);

            pthread_mutex_lock(&g_lock);
            if (ok) {
                g_records[i].status = STATUS_SENT;
                get_iso8601_time(g_records[i].sent_at, sizeof(g_records[i].sent_at));
                drained++;
            } else {
                printf("[FORWARDER] ThingsBoard unreachable. Keeping %d records buffered.\n",
                       g_record_count);
                break; /* Stop trying; retry on next cycle */
            }
        }

        if (drained > 0) {
            printf("[FORWARDER] Forwarded %d record(s) to ThingsBoard. Saving...\n", drained);
            save_storage_to_disk();
        }
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

/* ============================================================
 *  MQTT SUBSCRIBER THREAD (EMQX)
 *  Subscribe to EMQX broker, receive ESP32 telemetry messages.
 * ============================================================ */

/*
 * Parse JSON payload received from EMQX PUBLISH and store as a record.
 * Expected JSON format (M0/M1 schema):
 * {
 *   "schema_version": 1,
 *   "node_id": "esp32-node-01",
 *   "message_id": "uuid-xxx",
 *   "timestamp": "2024-01-01T12:00:00Z",
 *   "sensors": {
 *     "temperature_c": 25.5,
 *     "humidity_pct": 60.0,
 *     "pm25_ug_m3": 10.0,  // optional
 *     "co2_ppm": 400.0     // optional
 *   }
 * }
 */
static void process_mqtt_payload(const char *payload) {
    cJSON *root = cJSON_Parse(payload);
    if (!root) {
        fprintf(stderr, "[MQTT-SUB] Invalid JSON: %.100s...\n", payload);
        return;
    }

    cJSON *ver  = cJSON_GetObjectItem(root, "schema_version");
    cJSON *node = cJSON_GetObjectItem(root, "node_id");
    cJSON *msg  = cJSON_GetObjectItem(root, "message_id");
    cJSON *ts   = cJSON_GetObjectItem(root, "timestamp");
    cJSON *sens = cJSON_GetObjectItem(root, "sensors");

    if (!ver  || !cJSON_IsNumber(ver)  ||
        !node || !cJSON_IsString(node) ||
        !msg  || !cJSON_IsString(msg)  ||
        !ts   || !cJSON_IsString(ts)   ||
        !sens || !cJSON_IsObject(sens)) {
        fprintf(stderr, "[MQTT-SUB] Missing required JSON fields (schema_version/node_id/message_id/timestamp/sensors)\n");
        cJSON_Delete(root);
        return;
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

    int is_new = 0, rec_id = 0;
    insert_record(node->valuestring, msg->valuestring, ts->valuestring,
                  temp, has_temp, hum, has_hum, pm25, has_pm25, co2, has_co2,
                  &is_new, &rec_id);

    if (is_new)
        printf("[MQTT-SUB] NEW record #%d from '%s' [msg=%s]\n",
               rec_id, node->valuestring, msg->valuestring);
    else
        printf("[MQTT-SUB] Duplicate ignored from '%s' [msg=%s]\n",
               node->valuestring, msg->valuestring);

    cJSON_Delete(root);
}

/*
 * MQTT Subscriber Thread.
 * Connects to EMQX, subscribes to ESP32 topic, loops receiving PUBLISH packets.
 * Auto-reconnects on disconnection.
 */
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

        /* TCP connect to EMQX */
        int sock = tcp_connect(g_emqx_host, g_emqx_port);
        if (sock < 0) {
            printf("[MQTT-SUB] Cannot connect. Retrying in 15s...\n");
            sleep(15);
            continue;
        }

        /* Use longer recv timeout for subscriber loop (keepalive * 1.5 + margin) */
        struct timeval tv_long = { .tv_sec = MQTT_KEEPALIVE_SEC + 20, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv_long, sizeof(tv_long));

        /* MQTT CONNECT (EMQX public broker: no auth required) */
        if (mqtt_do_connect(sock, g_emqx_client_id, NULL, NULL) < 0) {
            fprintf(stderr, "[MQTT-SUB] CONNECT failed. Retrying in 15s...\n");
            close(sock);
            sleep(15);
            continue;
        }
        printf("[MQTT-SUB] Connected to EMQX broker OK.\n");

        /* SUBSCRIBE to ESP32 topic */
        uint8_t sub_pkt[256];
        int sub_len = mqtt_build_subscribe(sub_pkt, g_emqx_topic, 1);
        if (send(sock, sub_pkt, sub_len, 0) < 0) {
            close(sock);
            sleep(5);
            continue;
        }

        /* Wait for SUBACK (type 9) */
        int pkt_len;
        int type = mqtt_recv_packet(sock, rx_buf, MQTT_RX_BUFSIZE, &pkt_len);
        if (type != 9) {
            fprintf(stderr, "[MQTT-SUB] Expected SUBACK (9), got %d. Retrying...\n", type);
            close(sock);
            sleep(5);
            continue;
        }
        /* Check SUBACK return code (byte 4): 0=QoS0 granted, 128=fail */
        if (pkt_len >= 5 && rx_buf[4] == 0x80) {
            fprintf(stderr, "[MQTT-SUB] Subscription REJECTED by broker!\n");
            close(sock);
            sleep(15);
            continue;
        }

        printf("[MQTT-SUB] Subscribed to '%s'. Listening for ESP32 data...\n", g_emqx_topic);
        g_mqtt_sub_connected = 1;

        time_t last_ping = time(NULL);

        /* ---- Main receive loop ---- */
        while (g_running) {
            /* Send PINGREQ before keepalive deadline */
            if (time(NULL) - last_ping >= MQTT_KEEPALIVE_SEC - 5) {
                uint8_t ping[2];
                mqtt_build_pingreq(ping);
                if (send(sock, ping, 2, 0) < 0) {
                    fprintf(stderr, "[MQTT-SUB] PINGREQ send failed\n");
                    break;
                }
                last_ping = time(NULL);
            }

            int pkt_total;
            type = mqtt_recv_packet(sock, rx_buf, MQTT_RX_BUFSIZE, &pkt_total);

            if (type == -1) {
                fprintf(stderr, "[MQTT-SUB] Connection lost (recv timeout or error)\n");
                break;
            }
            if (type == -2) {
                fprintf(stderr, "[MQTT-SUB] Oversized packet received and discarded\n");
                continue;
            }

            if (type == 3) { /* PUBLISH */
                /*
                 * Parse PUBLISH fixed header + variable header.
                 * Fixed header:  rx_buf[0] = 0x30 | flags
                 * Remaining len: bytes starting at rx_buf[1] (variable-length encoding)
                 * Variable header starts right after the remaining-length bytes.
                 */
                uint8_t pkt_flags = rx_buf[0];
                int qos = (pkt_flags & 0x06) >> 1;

                /* Find start of variable header (skip fixed header byte + length bytes) */
                int var_start = 1;
                do { var_start++; } while (rx_buf[var_start - 1] & 0x80);
                /* var_start now points to first byte of variable header */

                uint8_t *vh      = rx_buf + var_start;
                int      vh_avail = pkt_total - var_start;

                if (vh_avail < 2) continue;

                /* Topic string */
                int topic_len = (vh[0] << 8) | vh[1];
                int vh_idx = 2;

                if (vh_idx + topic_len > vh_avail) continue;
                char topic_str[256] = {0};
                int  cpy_len = topic_len < 255 ? topic_len : 255;
                memcpy(topic_str, vh + vh_idx, cpy_len);
                vh_idx += topic_len;

                /* Packet identifier (only for QoS > 0) */
                if (qos > 0) vh_idx += 2;

                /* Payload */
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

            } else if (type == 13) {
                /* PINGRESP - keepalive acknowledged, nothing to do */

            } else {
                printf("[MQTT-SUB] Received packet type=%d, len=%d\n", type, pkt_total);
            }
        } /* end receive loop */

        g_mqtt_sub_connected = 0;
        close(sock);
        if (g_running) {
            printf("[MQTT-SUB] Disconnected. Reconnecting in 10s...\n");
            sleep(10);
        }
    }

    free(rx_buf);
    return NULL;
}

/* ============================================================
 *  HTTP SERVER (port 8080)
 *  - POST /api/v1/telemetry  : direct HTTP ingestion (for testing)
 *  - GET  /api/v1/health     : system status
 *  - POST /api/v1/control/cloud : simulate online/offline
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
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_http_response(fd, 400, "Bad Request",
            "{\"status\":\"error\",\"message\":\"Malformed JSON\"}");
        return;
    }

    cJSON *ver  = cJSON_GetObjectItem(root, "schema_version");
    cJSON *node = cJSON_GetObjectItem(root, "node_id");
    cJSON *msg  = cJSON_GetObjectItem(root, "message_id");
    cJSON *ts   = cJSON_GetObjectItem(root, "timestamp");
    cJSON *sens = cJSON_GetObjectItem(root, "sensors");

    if (!ver  || !cJSON_IsNumber(ver)  ||
        !node || !cJSON_IsString(node) ||
        !msg  || !cJSON_IsString(msg)  ||
        !ts   || !cJSON_IsString(ts)   ||
        !sens || !cJSON_IsObject(sens)) {
        cJSON_Delete(root);
        send_http_response(fd, 400, "Bad Request",
            "{\"status\":\"error\",\"message\":\"Missing required fields\"}");
        return;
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

    int is_new = 0, rec_id = 0;
    insert_record(node->valuestring, msg->valuestring, ts->valuestring,
                  temp, has_temp, hum, has_hum, pm25, has_pm25, co2, has_co2,
                  &is_new, &rec_id);

    char resp[256];
    if (is_new) {
        printf("[HTTP] Stored from '%s' [%s] -> record #%d\n",
               node->valuestring, msg->valuestring, rec_id);
        snprintf(resp, sizeof(resp),
                 "{\"status\":\"success\",\"action\":\"stored\",\"record_id\":%d}", rec_id);
        send_http_response(fd, 201, "Created", resp);
    } else {
        snprintf(resp, sizeof(resp),
                 "{\"status\":\"success\",\"action\":\"duplicate_ignored\",\"record_id\":%d}", rec_id);
        send_http_response(fd, 200, "OK", resp);
    }
    cJSON_Delete(root);
}

static void handle_get_health(int fd) {
    pthread_mutex_lock(&g_lock);
    int pending  = 0, sent = 0;
    for (int i = 0; i < g_record_count; i++) {
        if      (g_records[i].status == STATUS_PENDING) pending++;
        else if (g_records[i].status == STATUS_SENT)    sent++;
    }
    long uptime   = (long)(time(NULL) - g_start_time);
    int  online   = g_cloud_online;
    int  total    = g_record_count;
    int  mqtt_up  = g_mqtt_sub_connected;
    pthread_mutex_unlock(&g_lock);

    char resp[1024];
    snprintf(resp, sizeof(resp),
        "{\n"
        "  \"gateway\": \"MYIR MYS-6ULX-IND (ARM i.MX6 C Gateway)\",\n"
        "  \"group\": \"N06 - Do An 1 CE201 UIT\",\n"
        "  \"status\": \"HEALTHY\",\n"
        "  \"uptime_seconds\": %ld,\n"
        "  \"mqtt_subscriber\": {\n"
        "    \"connected\": %s,\n"
        "    \"broker\": \"%s:%d\",\n"
        "    \"topic\": \"%s\"\n"
        "  },\n"
        "  \"mqtt_publisher\": {\n"
        "    \"host\": \"%s:%d\",\n"
        "    \"topic\": \"%s\",\n"
        "    \"protocol\": \"MQTT 3.1.1\"\n"
        "  },\n"
        "  \"storage\": {\n"
        "    \"total_records\": %d,\n"
        "    \"pending_records\": %d,\n"
        "    \"sent_records\": %d\n"
        "  },\n"
        "  \"cloud_online\": %s\n"
        "}",
        uptime,
        mqtt_up ? "true" : "false", g_emqx_host, g_emqx_port, g_emqx_topic,
        g_tb_host, g_tb_port, g_tb_pub_topic,
        total, pending, sent,
        online ? "true" : "false");

    send_http_response(fd, 200, "OK", resp);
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

static void handle_client(int fd) {
    char buffer[BUFFER_SIZE];
    int bytes = (int)read(fd, buffer, sizeof(buffer) - 1);
    if (bytes <= 0) { close(fd); return; }
    buffer[bytes] = '\0';

    char method[16], path[128];
    sscanf(buffer, "%15s %127s", method, path);
    char *body = strstr(buffer, "\r\n\r\n");
    if (body) body += 4; else body = "";

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/v1/telemetry") == 0)
        handle_post_telemetry(fd, body);
    else if (strcmp(method, "GET") == 0 &&
             (strcmp(path, "/api/v1/health") == 0 || strcmp(path, "/") == 0))
        handle_get_health(fd);
    else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/v1/control/cloud") == 0)
        handle_control_cloud(fd, body);
    else
        send_http_response(fd, 404, "Not Found", "{\"error\":\"Not Found\"}");

    close(fd);
}

/* ============================================================
 *  SIGNAL HANDLER & MAIN
 * ============================================================ */
/*
 * Signal handler: chi set flag, KHONG goi printf/exit/malloc trong handler
 * (nhung ham nay khong async-signal-safe, gay undefined behavior)
 * Main loop se tu thoat khi thay g_running = 0.
 */
static void sig_handler(int sig) {
    (void)sig;
    g_running = 0;  /* atomic write to volatile int - safe in signal handler */
}

int main(int argc, char *argv[]) {
    int port = HTTP_PORT;
    if (argc >= 2) {
        port = atoi(argv[1]);
        if (port <= 0) port = HTTP_PORT;
    }

    signal(SIGINT,  sig_handler);
    signal(SIGTERM, sig_handler);
    g_start_time = time(NULL);

    /* Doc cau hinh tu file (neu co), ghi de default #define */
    load_config();

    printf("============================================================\n");
    printf("  MYIR MYS-6ULX-IND Embedded C Gateway (Do An 1 N06)\n");
    printf("  MQTT Subscribe : %s:%d\n", g_emqx_host, g_emqx_port);
    printf("  MQTT Topic     : %s\n",    g_emqx_topic);
    printf("  MQTT Publish   : %s:%d  (ThingsBoard token: %s)\n",
           g_tb_host, g_tb_port, g_tb_token);
    printf("  HTTP Server    : 0.0.0.0:%d\n", port);
    printf("  Buffer size    : %d records max\n", MAX_RECORDS);
    printf("============================================================\n");

    load_storage_from_disk();

    /* Thread 1: Store-and-Forward (PENDING -> ThingsBoard via MQTT) */
    pthread_t snf_thread;
    if (pthread_create(&snf_thread, NULL, store_and_forward_thread, NULL) != 0) {
        perror("pthread_create store_and_forward");
        return 1;
    }

    /* Thread 2: MQTT Subscriber (EMQX -> local storage) */
    pthread_t mqtt_thread;
    if (pthread_create(&mqtt_thread, NULL, mqtt_subscriber_thread, NULL) != 0) {
        perror("pthread_create mqtt_subscriber");
        return 1;
    }

    /* Main thread: HTTP Server */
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
    printf("[INFO] Ready. Waiting for ESP32 nodes via MQTT...\n");

    while (g_running) {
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

    /* Graceful shutdown: luu trang thai truoc khi thoat */
    printf("\n[GATEWAY] Shutting down (signal received)...\n");
    save_storage_to_disk();
    printf("[GATEWAY] State saved. Goodbye.\n");
    return 0;
}
