/*
 * Standalone Embedded Linux C Gateway for MYIR MYS-6ULX-IND (i.MX6 ARM Cortex-A7)
 * Project: Do An 1 (CE201 - UIT) - Group N06
 * Author: Mai The Hung (24520598)
 * Features:
 *   - HTTP REST Ingestion Server (Port 8080)
 *   - M0/M1 JSON Validator with Sensor Fault Null Handling
 *   - Persistent Flash-optimized Storage with Deduplication (Idempotency)
 *   - Store-and-Forward Engine with Offline Buffering
 *   - Low-memory footprint (< 2MB RAM), runs natively on ARM Linux without Python!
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

#define DEFAULT_PORT 8080
#define BUFFER_SIZE 8192
#define MAX_RECORDS 2000
#define STORAGE_FILE "gateway_records.dat"

typedef enum {
    STATUS_PENDING = 0,
    STATUS_SENT = 1,
    STATUS_FAILED = 2
} RecordStatus;

typedef struct {
    int id;
    char message_id[64];
    char node_id[32];
    char timestamp[32];
    double temperature_c;
    int has_temp;
    double humidity_pct;
    int has_hum;
    double pm25_ug_m3;
    int has_pm25;
    double co2_ppm;
    int has_co2;
    RecordStatus status;
    char created_at[32];
    char sent_at[32];
} TelemetryRecord;

/* Global state */
static TelemetryRecord g_records[MAX_RECORDS];
static int g_record_count = 0;
static int g_next_id = 1;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_running = 1;
static int g_cloud_online = 1;  /* 1: Online, 0: Offline (simulated or real) */
static time_t g_start_time = 0;

static void get_iso8601_time(char *buf, size_t max_len) {
    time_t now = time(NULL);
    struct tm *tm_info = gmtime(&now);
    strftime(buf, max_len, "%Y-%m-%dT%H:%M:%SZ", tm_info);
}

/* Save persistent state to file */
static void save_storage_to_disk() {
    FILE *f = fopen(STORAGE_FILE, "wb");
    if (!f) return;
    fwrite(&g_record_count, sizeof(int), 1, f);
    fwrite(&g_next_id, sizeof(int), 1, f);
    if (g_record_count > 0) {
        fwrite(g_records, sizeof(TelemetryRecord), g_record_count, f);
    }
    fclose(f);
}

/* Load persistent state from file */
static void load_storage_from_disk() {
    FILE *f = fopen(STORAGE_FILE, "rb");
    if (!f) return;
    if (fread(&g_record_count, sizeof(int), 1, f) != 1) { fclose(f); return; }
    if (fread(&g_next_id, sizeof(int), 1, f) != 1) { fclose(f); return; }
    if (g_record_count > 0 && g_record_count <= MAX_RECORDS) {
        fread(g_records, sizeof(TelemetryRecord), g_record_count, f);
    }
    fclose(f);
    printf("[STORAGE] Loaded %d existing records from %s\n", g_record_count, STORAGE_FILE);
}

/* Check if message_id is duplicate (Idempotency) */
static int find_record_by_message_id(const char *msg_id) {
    for (int i = 0; i < g_record_count; i++) {
        if (strcmp(g_records[i].message_id, msg_id) == 0) {
            return i;
        }
    }
    return -1;
}

/* Insert new record */
static int insert_record(const char *node_id, const char *msg_id, const char *timestamp,
                         double temp, int has_temp, double hum, int has_hum,
                         double pm25, int has_pm25, double co2, int has_co2,
                         int *out_is_new, int *out_id) {
    pthread_mutex_lock(&g_lock);

    int existing_idx = find_record_by_message_id(msg_id);
    if (existing_idx >= 0) {
        *out_is_new = 0;
        *out_id = g_records[existing_idx].id;
        pthread_mutex_unlock(&g_lock);
        return 0; /* Duplicate acknowledged */
    }

    if (g_record_count >= MAX_RECORDS) {
        /* Purge oldest SENT record */
        int purge_idx = -1;
        for (int i = 0; i < g_record_count; i++) {
            if (g_records[i].status == STATUS_SENT) {
                purge_idx = i;
                break;
            }
        }
        if (purge_idx >= 0) {
            memmove(&g_records[purge_idx], &g_records[purge_idx + 1],
                    (g_record_count - purge_idx - 1) * sizeof(TelemetryRecord));
            g_record_count--;
        } else {
            printf("[WARNING] Buffer full of PENDING records! Preserving unsent data.\n");
            pthread_mutex_unlock(&g_lock);
            return -1;
        }
    }

    TelemetryRecord *r = &g_records[g_record_count++];
    memset(r, 0, sizeof(TelemetryRecord));
    r->id = g_next_id++;
    strncpy(r->message_id, msg_id, sizeof(r->message_id) - 1);
    strncpy(r->node_id, node_id, sizeof(r->node_id) - 1);
    strncpy(r->timestamp, timestamp, sizeof(r->timestamp) - 1);
    r->temperature_c = temp;
    r->has_temp = has_temp;
    r->humidity_pct = hum;
    r->has_hum = has_hum;
    r->pm25_ug_m3 = pm25;
    r->has_pm25 = has_pm25;
    r->co2_ppm = co2;
    r->has_co2 = has_co2;
    r->status = STATUS_PENDING;
    get_iso8601_time(r->created_at, sizeof(r->created_at));

    *out_is_new = 1;
    *out_id = r->id;

    save_storage_to_disk();
    pthread_mutex_unlock(&g_lock);
    return 0;
}

/* Send single TelemetryRecord to ThingsBoard Cloud via HTTP POST */
static int forward_to_thingsboard(const TelemetryRecord *rec) {
    cJSON *root = cJSON_CreateObject();
    if (!root) return 0;

    cJSON_AddStringToObject(root, "node_id", rec->node_id);
    cJSON_AddStringToObject(root, "message_id", rec->message_id);
    if (rec->has_temp) cJSON_AddNumberToObject(root, "temperature", rec->temperature_c);
    if (rec->has_hum)  cJSON_AddNumberToObject(root, "humidity", rec->humidity_pct);
    if (rec->has_pm25) cJSON_AddNumberToObject(root, "pm25", rec->pm25_ug_m3);
    if (rec->has_co2)  cJSON_AddNumberToObject(root, "co2", rec->co2_ppm);

    char *json_body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json_body) return 0;

    struct sockaddr_in serv_addr;
    memset(&serv_addr, 0, sizeof(serv_addr));
    serv_addr.sin_family = AF_INET;
    serv_addr.sin_port = htons(80);
    if (inet_pton(AF_INET, "44.193.166.37", &serv_addr.sin_addr) <= 0) {
        free(json_body);
        return 0;
    }

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock < 0) {
        free(json_body);
        return 0;
    }

    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(sock, (struct sockaddr *)&serv_addr, sizeof(serv_addr)) < 0) {
        close(sock);
        free(json_body);
        return 0;
    }

    char req[2048];
    int req_len = snprintf(req, sizeof(req),
        "POST /api/v1/imx6_linux_gateway_uit/telemetry HTTP/1.1\r\n"
        "Host: thingsboard.cloud\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n\r\n%s",
        strlen(json_body), json_body);
    free(json_body);

    if (send(sock, req, req_len, 0) < 0) {
        close(sock);
        return 0;
    }

    char resp[512];
    int n = recv(sock, resp, sizeof(resp) - 1, 0);
    close(sock);

    if (n > 0) {
        resp[n] = '\0';
        if (strstr(resp, "HTTP/1.1 200") != NULL || strstr(resp, "HTTP/1.0 200") != NULL) {
            return 1;
        }
    }
    return 0;
}

/* Background Store-and-Forward Worker Thread */
static void *store_and_forward_thread(void *arg) {
    (void)arg;
    printf("[FORWARDER] Store-and-Forward worker started (Live HTTP -> thingsboard.cloud).\n");

    while (g_running) {
        sleep(2);

        pthread_mutex_lock(&g_lock);
        if (!g_cloud_online) {
            pthread_mutex_unlock(&g_lock);
            continue; /* Cloud is offline: buffer stays in PENDING */
        }

        int drained = 0;
        char now_buf[32];
        get_iso8601_time(now_buf, sizeof(now_buf));

        for (int i = 0; i < g_record_count; i++) {
            if (g_records[i].status == STATUS_PENDING) {
                if (forward_to_thingsboard(&g_records[i])) {
                    g_records[i].status = STATUS_SENT;
                    strncpy(g_records[i].sent_at, now_buf, sizeof(g_records[i].sent_at) - 1);
                    drained++;
                } else {
                    printf("[FORWARDER] Cloud uplink unreachable. Keeping records in PENDING buffer.\n");
                    break;
                }
            }
        }

        if (drained > 0) {
            printf("[FORWARDER] Forwarded %d buffered records to ThingsBoard Cloud. Status updated to SENT.\n", drained);
            save_storage_to_disk();
        }
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

/* HTTP Helpers */
static void send_http_response(int client_fd, int status_code, const char *status_text, const char *json_body) {
    char header[512];
    int body_len = json_body ? strlen(json_body) : 0;
    int header_len = snprintf(header, sizeof(header),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: %d\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n\r\n",
        status_code, status_text, body_len);

    write(client_fd, header, header_len);
    if (body_len > 0) {
        write(client_fd, json_body, body_len);
    }
}

static void handle_post_telemetry(int client_fd, const char *body) {
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_http_response(client_fd, 400, "Bad Request", "{\"status\":\"error\",\"message\":\"Malformed JSON\"}");
        return;
    }

    cJSON *ver_item = cJSON_GetObjectItem(root, "schema_version");
    cJSON *node_item = cJSON_GetObjectItem(root, "node_id");
    cJSON *msg_item = cJSON_GetObjectItem(root, "message_id");
    cJSON *ts_item = cJSON_GetObjectItem(root, "timestamp");
    cJSON *sensors = cJSON_GetObjectItem(root, "sensors");

    if (!ver_item || !cJSON_IsNumber(ver_item) ||
        !node_item || !cJSON_IsString(node_item) ||
        !msg_item || !cJSON_IsString(msg_item) ||
        !ts_item || !cJSON_IsString(ts_item) ||
        !sensors || !cJSON_IsObject(sensors)) {
        cJSON_Delete(root);
        send_http_response(client_fd, 400, "Bad Request",
            "{\"status\":\"error\",\"message\":\"Missing required fields: schema_version, node_id, message_id, timestamp, sensors\"}");
        return;
    }

    double temp = 0.0, hum = 0.0, pm25 = 0.0, co2 = 0.0;
    int has_temp = 0, has_hum = 0, has_pm25 = 0, has_co2 = 0;

    cJSON *t = cJSON_GetObjectItem(sensors, "temperature_c");
    if (t && cJSON_IsNumber(t)) { temp = t->valuedouble; has_temp = 1; }

    cJSON *h = cJSON_GetObjectItem(sensors, "humidity_pct");
    if (h && cJSON_IsNumber(h)) { hum = h->valuedouble; has_hum = 1; }

    cJSON *p = cJSON_GetObjectItem(sensors, "pm25_ug_m3");
    if (p && cJSON_IsNumber(p)) { pm25 = p->valuedouble; has_pm25 = 1; }

    cJSON *c = cJSON_GetObjectItem(sensors, "co2_ppm");
    if (c && cJSON_IsNumber(c)) { co2 = c->valuedouble; has_co2 = 1; }

    int is_new = 0, rec_id = 0;
    insert_record(node_item->valuestring, msg_item->valuestring, ts_item->valuestring,
                  temp, has_temp, hum, has_hum, pm25, has_pm25, co2, has_co2,
                  &is_new, &rec_id);

    char resp[256];
    if (is_new) {
        printf("[INGESTION] Received from '%s' [ID %s] -> Stored record #%d\n",
               node_item->valuestring, msg_item->valuestring, rec_id);
        snprintf(resp, sizeof(resp),
                 "{\"status\":\"success\",\"action\":\"stored\",\"record_id\":%d,\"message_id\":\"%s\"}",
                 rec_id, msg_item->valuestring);
        send_http_response(client_fd, 201, "Created", resp);
    } else {
        printf("[INGESTION] Duplicate message ignored: '%s' [ID %s]\n",
               node_item->valuestring, msg_item->valuestring);
        snprintf(resp, sizeof(resp),
                 "{\"status\":\"success\",\"action\":\"duplicate_ignored\",\"record_id\":%d,\"message_id\":\"%s\"}",
                 rec_id, msg_item->valuestring);
        send_http_response(client_fd, 200, "OK", resp);
    }
    cJSON_Delete(root);
}

static void handle_get_health(int client_fd) {
    pthread_mutex_lock(&g_lock);
    int pending = 0, sent = 0;
    for (int i = 0; i < g_record_count; i++) {
        if (g_records[i].status == STATUS_PENDING) pending++;
        else if (g_records[i].status == STATUS_SENT) sent++;
    }
    long uptime = (long)(time(NULL) - g_start_time);
    int is_online = g_cloud_online;
    int total = g_record_count;
    pthread_mutex_unlock(&g_lock);

    char resp[512];
    snprintf(resp, sizeof(resp),
        "{\n"
        "  \"gateway\": \"MYIR MYS-6ULX-IND (ARM Cortex-A7 C Gateway)\",\n"
        "  \"status\": \"HEALTHY\",\n"
        "  \"uptime_seconds\": %ld,\n"
        "  \"database\": {\n"
        "    \"total_records\": %d,\n"
        "    \"pending_records\": %d,\n"
        "    \"sent_records\": %d\n"
        "  },\n"
        "  \"cloud_uplink\": {\n"
        "    \"is_online\": %s\n"
        "  }\n"
        "}",
        uptime, total, pending, sent, is_online ? "true" : "false");

    send_http_response(client_fd, 200, "OK", resp);
}

static void handle_control_cloud(int client_fd, const char *body) {
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        send_http_response(client_fd, 400, "Bad Request", "{\"status\":\"error\"}");
        return;
    }
    cJSON *on = cJSON_GetObjectItem(root, "mock_online");
    if (on && cJSON_IsBool(on)) {
        pthread_mutex_lock(&g_lock);
        g_cloud_online = cJSON_IsTrue(on);
        int state = g_cloud_online;
        pthread_mutex_unlock(&g_lock);

        printf(">>> [CLOUD SIMULATION] State changed: %s <<<\n", state ? "ONLINE" : "OFFLINE");
        char resp[128];
        snprintf(resp, sizeof(resp), "{\"status\":\"success\",\"mock_online\":%s}", state ? "true" : "false");
        send_http_response(client_fd, 200, "OK", resp);
    } else {
        send_http_response(client_fd, 400, "Bad Request", "{\"status\":\"error\",\"message\":\"Missing mock_online\"}");
    }
    cJSON_Delete(root);
}

static void handle_client(int client_fd) {
    char buffer[BUFFER_SIZE];
    int total_read = 0;
    int bytes = read(client_fd, buffer, sizeof(buffer) - 1);
    if (bytes <= 0) {
        close(client_fd);
        return;
    }
    buffer[bytes] = '\0';

    char method[16], path[128];
    sscanf(buffer, "%15s %127s", method, path);

    char *body = strstr(buffer, "\r\n\r\n");
    if (body) body += 4;
    else body = "";

    if (strcmp(method, "POST") == 0 && strcmp(path, "/api/v1/telemetry") == 0) {
        handle_post_telemetry(client_fd, body);
    } else if (strcmp(method, "GET") == 0 && (strcmp(path, "/api/v1/health") == 0 || strcmp(path, "/") == 0)) {
        handle_get_health(client_fd);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/api/v1/control/cloud") == 0) {
        handle_control_cloud(client_fd, body);
    } else {
        send_http_response(client_fd, 404, "Not Found", "{\"error\":\"Not Found\"}");
    }
    close(client_fd);
}

static void sig_handler(int sig) {
    (void)sig;
    printf("\n[GATEWAY] Shutting down cleanly...\n");
    g_running = 0;
    save_storage_to_disk();
    exit(0);
}

int main(int argc, char *argv[]) {
    int port = DEFAULT_PORT;
    if (argc >= 2) {
        port = atoi(argv[1]);
        if (port <= 0) port = DEFAULT_PORT;
    }

    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);
    g_start_time = time(NULL);

    printf("==================================================================\n");
    printf("  MYIR MYS-6ULX-IND EMBEDDED C GATEWAY (Do An 1 - CE201 N06)\n");
    printf("  Architecture: NXP i.MX 6ULL ARM Cortex-A7 (Native C Binary)\n");
    printf("  Port: %d | Flash Storage: %s\n", port, STORAGE_FILE);
    printf("==================================================================\n");

    load_storage_from_disk();

    pthread_t snf_thread;
    if (pthread_create(&snf_thread, NULL, store_and_forward_thread, NULL) != 0) {
        perror("pthread_create");
        return 1;
    }

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("socket");
        return 1;
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(server_fd);
        return 1;
    }

    if (listen(server_fd, 20) < 0) {
        perror("listen");
        close(server_fd);
        return 1;
    }

    printf("[HTTP] Listening for ESP32 nodes on http://0.0.0.0:%d\n", port);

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
    return 0;
}
