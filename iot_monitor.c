#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <math.h>
#include <mosquitto.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#if defined(__has_include)
#  if __has_include(<cjson/cJSON.h>)
#    include <cjson/cJSON.h>
#  else
#    include <cJSON.h>
#  endif
#else
#  include <cjson/cJSON.h>
#endif

#define DEFAULT_HOST             "localhost"
#define DEFAULT_PORT             1883
#define DEFAULT_QOS              0

#define TELEMETRY_TOPIC          "iot/devices/+/telemetry"

#define MQTT_KEEPALIVE_SEC       60

#define RECONNECT_MIN_DELAY      2
#define RECONNECT_MAX_DELAY      10

#define DEVICE_ID_MAX_LEN        64
#define ALERT_TOPIC_MAX_LEN      128
#define INITIAL_DEVICE_CAPACITY  8

#define DEFAULT_TEMP_THRESHOLD     30.0
#define DEFAULT_HUMIDITY_THRESHOLD 80.0
#define DEFAULT_BATTERY_THRESHOLD  20

#define DEFAULT_OFFLINE_TIMEOUT  10
#define DEFAULT_SUMMARY_INTERVAL 10

#define ALERT_HIGH_TEMPERATURE   "HIGH_TEMPERATURE"
#define ALERT_HIGH_HUMIDITY      "HIGH_HUMIDITY"
#define ALERT_LOW_BATTERY        "LOW_BATTERY"

typedef struct {
    char device_id[DEVICE_ID_MAX_LEN];
    double temperature;
    double humidity;
    int battery;
    time_t last_timestamp;
    time_t last_seen;
    bool offline;
} Device;

typedef struct {
    Device *items;
    size_t count;
    size_t capacity;
} DeviceList;

typedef struct {
    FILE *file;
} Logger;

typedef struct {
    const char *host;
    int port;
    const char *log_file;
    int qos;
    double temp_threshold;
    double hum_threshold;
    int battery_threshold;
    int offline_timeout;
    int summary_interval;
    bool run_tests;
} AppConfig;

typedef struct {
    AppConfig config;
    DeviceList devices;
    Logger logger;
    pthread_mutex_t lock;
} AppContext;

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int signum)
{
    (void)signum;
    g_running = 0;
}

static void setup_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);

    sa.sa_flags = 0;

    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

static void format_time(time_t ts, char *buf, size_t buf_size)
{
    struct tm tm_info;
    if (localtime_r(&ts, &tm_info) != NULL) {
        strftime(buf, buf_size, "%H:%M:%S", &tm_info);
    } else {
        snprintf(buf, buf_size, "00:00:00");
    }
}

static void format_elapsed(long seconds, char *buf, size_t buf_size)
{
    if (seconds < 0) {
        seconds = 0;
    }

    if (seconds < 60) {
        snprintf(buf, buf_size, "%lds ago", seconds);
    } else if (seconds < 3600) {
        snprintf(buf, buf_size, "%ldm %02lds ago", seconds / 60, seconds % 60);
    } else {
        snprintf(buf, buf_size, "%ldh %02ldm ago", seconds / 3600, (seconds % 3600) / 60);
    }
}

static bool logger_init(Logger *log, const char *filepath)
{
    log->file = NULL;
    if (filepath == NULL) {
        return true;
    }

    log->file = fopen(filepath, "a");
    if (log->file == NULL) {
        perror("Failed to open log file");
        return false;
    }

    return true;
}

static void logger_close(Logger *log)
{
    if (log->file != NULL) {
        fclose(log->file);
        log->file = NULL;
    }
}

static void logger_log_telemetry(Logger *log, const Device *device)
{
    char time_buf[16];
    format_time(device->last_timestamp, time_buf, sizeof(time_buf));

    printf("[%s] Device: %s\n"
           "Temperature: %.1f C\n"
           "Humidity:    %.1f %%\n"
           "Battery:     %d %%\n\n",
           time_buf,
           device->device_id,
           device->temperature,
           device->humidity,
           device->battery);
    fflush(stdout);

    if (log->file != NULL) {
        fprintf(log->file,
                "[%s] Device: %s\n"
                "Temperature: %.1f C\n"
                "Humidity:    %.1f %%\n"
                "Battery:     %d %%\n\n",
                time_buf,
                device->device_id,
                device->temperature,
                device->humidity,
                device->battery);
        fflush(log->file);
    }
}

static void logger_log_alert(Logger *log, const char *device_id,
                             const char *alert_type, double value,
                             time_t timestamp)
{
    char time_buf[16];
    format_time(timestamp, time_buf, sizeof(time_buf));

    printf("[%s] ALERT [%s]: %s (value: %.1f)\n",
           time_buf, device_id, alert_type, value);
    fflush(stdout);

    if (log->file != NULL) {
        fprintf(log->file,
                "[%s] ALERT [%s]: %s (value: %.1f)\n",
                time_buf, device_id, alert_type, value);
        fflush(log->file);
    }
}

static void logger_log_info(Logger *log, const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    vprintf(fmt, args);
    printf("\n");
    fflush(stdout);
    va_end(args);

    if (log->file != NULL) {
        va_start(args, fmt);
        vfprintf(log->file, fmt, args);
        fprintf(log->file, "\n");
        fflush(log->file);
        va_end(args);
    }
}

static void logger_log_error(Logger *log, const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    fprintf(stderr, "\n");
    fflush(stderr);
    va_end(args);

    if (log->file != NULL) {
        va_start(args, fmt);
        fprintf(log->file, "ERROR: ");
        vfprintf(log->file, fmt, args);
        fprintf(log->file, "\n");
        fflush(log->file);
        va_end(args);
    }
}

static void logger_log_summary(Logger *log, const DeviceList *list, time_t now)
{
    if (list->count == 0) {
        logger_log_info(log, "--- Device Summary (0 known devices) ---\n");
        return;
    }

    logger_log_info(log, "--- Device Summary (%zu known) ---", list->count);
    logger_log_info(log, "%-16s %8s %8s %8s %12s   %-7s",
                    "Device ID", "Temp(C)", "Hum(%)", "Bat(%)", "Last Seen", "Status");
    logger_log_info(log, "---------------------------------------------------------------------");

    for (size_t i = 0; i < list->count; i++) {
        const Device *dev = &list->items[i];
        char elapsed_buf[32];
        long elapsed = (long)difftime(now, dev->last_seen);
        format_elapsed(elapsed, elapsed_buf, sizeof(elapsed_buf));

        logger_log_info(log, "%-16s %8.1f %8.1f %8d %12s   %-7s",
                        dev->device_id,
                        dev->temperature,
                        dev->humidity,
                        dev->battery,
                        elapsed_buf,
                        dev->offline ? "OFFLINE" : "ONLINE");
    }

    logger_log_info(log, "---------------------------------------------------------------------\n");
}

static void device_list_init(DeviceList *list)
{
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

static void device_list_free(DeviceList *list)
{
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->capacity = 0;
}

static Device *device_list_find(DeviceList *list, const char *device_id)
{
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->items[i].device_id, device_id) == 0) {
            return &list->items[i];
        }
    }
    return NULL;
}

static Device *device_list_upsert(DeviceList *list, const Device *data,
                                  bool *was_offline)
{
    if (was_offline != NULL) {
        *was_offline = false;
    }

    Device *existing = device_list_find(list, data->device_id);
    if (existing != NULL) {
        if (was_offline != NULL && existing->offline) {
            *was_offline = true;
        }
        *existing = *data;
        return existing;
    }

    if (list->count == list->capacity) {
        size_t new_capacity = (list->capacity == 0)
                                  ? INITIAL_DEVICE_CAPACITY
                                  : list->capacity * 2;
        Device *resized = realloc(list->items, new_capacity * sizeof(Device));
        if (resized == NULL) {
            return NULL;
        }
        list->items = resized;
        list->capacity = new_capacity;
    }

    list->items[list->count] = *data;
    list->count++;
    return &list->items[list->count - 1];
}

static void check_offline_devices(AppContext *ctx, time_t now)
{
    if (ctx->config.offline_timeout <= 0) {
        return;
    }

    for (size_t i = 0; i < ctx->devices.count; i++) {
        Device *dev = &ctx->devices.items[i];
        long elapsed = (long)difftime(now, dev->last_seen);

        if (!dev->offline && elapsed >= ctx->config.offline_timeout) {
            dev->offline = true;
            char time_buf[16];
            format_time(now, time_buf, sizeof(time_buf));
            logger_log_error(&ctx->logger,
                             "[%s] WARNING [%s]: Device appears OFFLINE (no telemetry for %lds)",
                             time_buf, dev->device_id, elapsed);
        }
    }
}

static void set_error(char *err_buf, size_t err_buf_size, const char *msg)
{
    if (err_buf != NULL && err_buf_size > 0) {
        snprintf(err_buf, err_buf_size, "%s", msg);
    }
}

static bool is_valid_device_id(const char *id)
{
    if (id == NULL || id[0] == '\0') {
        return false;
    }

    size_t len = strlen(id);
    if (len >= DEVICE_ID_MAX_LEN) {
        return false;
    }

    for (size_t i = 0; i < len; i++) {
        if (id[i] == '/' || id[i] == '+' || id[i] == '#') {
            return false;
        }
    }

    return true;
}

static bool telemetry_parse(const char *payload, size_t payload_len,
                            Device *out_device, char *err_buf,
                            size_t err_buf_size)
{
    if (payload == NULL || payload_len == 0) {
        set_error(err_buf, err_buf_size, "empty payload");
        return false;
    }

    char *json_text = malloc(payload_len + 1);
    if (json_text == NULL) {
        set_error(err_buf, err_buf_size, "out of memory");
        return false;
    }
    memcpy(json_text, payload, payload_len);
    json_text[payload_len] = '\0';

    cJSON *root = cJSON_Parse(json_text);
    free(json_text);

    if (root == NULL) {
        set_error(err_buf, err_buf_size, "malformed JSON");
        return false;
    }

    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        set_error(err_buf, err_buf_size, "JSON root must be an object");
        return false;
    }

    const cJSON *id_item   = cJSON_GetObjectItemCaseSensitive(root, "device_id");
    const cJSON *temp_item = cJSON_GetObjectItemCaseSensitive(root, "temperature");
    const cJSON *hum_item  = cJSON_GetObjectItemCaseSensitive(root, "humidity");
    const cJSON *bat_item  = cJSON_GetObjectItemCaseSensitive(root, "battery");
    const cJSON *ts_item   = cJSON_GetObjectItemCaseSensitive(root, "timestamp");

    if (!cJSON_IsString(id_item) || !is_valid_device_id(id_item->valuestring)) {
        cJSON_Delete(root);
        set_error(err_buf, err_buf_size, "missing or invalid 'device_id'");
        return false;
    }

    if (!cJSON_IsNumber(temp_item) || !isfinite(temp_item->valuedouble)) {
        cJSON_Delete(root);
        set_error(err_buf, err_buf_size, "missing or invalid 'temperature'");
        return false;
    }

    if (!cJSON_IsNumber(hum_item) || !isfinite(hum_item->valuedouble) ||
        hum_item->valuedouble < 0.0 || hum_item->valuedouble > 100.0) {
        cJSON_Delete(root);
        set_error(err_buf, err_buf_size, "missing or invalid 'humidity' (expected 0..100)");
        return false;
    }

    if (!cJSON_IsNumber(bat_item) || !isfinite(bat_item->valuedouble) ||
        bat_item->valuedouble < 0.0 || bat_item->valuedouble > 100.0) {
        cJSON_Delete(root);
        set_error(err_buf, err_buf_size, "missing or invalid 'battery' (expected 0..100)");
        return false;
    }

    if (!cJSON_IsNumber(ts_item) || !isfinite(ts_item->valuedouble) ||
        ts_item->valuedouble <= 0.0) {
        cJSON_Delete(root);
        set_error(err_buf, err_buf_size, "missing or invalid 'timestamp'");
        return false;
    }

    memset(out_device, 0, sizeof(*out_device));
    snprintf(out_device->device_id, sizeof(out_device->device_id),
             "%s", id_item->valuestring);
    out_device->temperature    = temp_item->valuedouble;
    out_device->humidity       = hum_item->valuedouble;
    out_device->battery        = (int)bat_item->valuedouble;
    out_device->last_timestamp = (time_t)ts_item->valuedouble;
    out_device->last_seen      = time(NULL);
    out_device->offline        = false;

    cJSON_Delete(root);
    return true;
}

static char *telemetry_build_alert_json(const char *device_id,
                                        const char *alert_type,
                                        double value, time_t timestamp)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return NULL;
    }

    if (cJSON_AddStringToObject(root, "device_id", device_id) == NULL ||
        cJSON_AddStringToObject(root, "alert", alert_type) == NULL ||
        cJSON_AddNumberToObject(root, "value", value) == NULL ||
        cJSON_AddNumberToObject(root, "timestamp", (double)timestamp) == NULL) {
        cJSON_Delete(root);
        return NULL;
    }

    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json_str;
}

static void publish_alert(struct mosquitto *mosq, AppContext *ctx,
                          const char *device_id, const char *alert_type,
                          double value, time_t timestamp)
{
    logger_log_alert(&ctx->logger, device_id, alert_type, value, timestamp);

    char topic[ALERT_TOPIC_MAX_LEN];
    int topic_len = snprintf(topic, sizeof(topic), "iot/devices/%s/alert", device_id);
    if (topic_len < 0 || (size_t)topic_len >= sizeof(topic)) {
        logger_log_error(&ctx->logger, "Alert topic too long for device '%s'", device_id);
        return;
    }

    char *payload = telemetry_build_alert_json(device_id, alert_type, value, timestamp);
    if (payload == NULL) {
        logger_log_error(&ctx->logger, "Failed to build alert JSON for device '%s'", device_id);
        return;
    }

    int rc = mosquitto_publish(mosq, NULL, topic, (int)strlen(payload),
                               payload, ctx->config.qos, false);
    if (rc != MOSQ_ERR_SUCCESS) {
        logger_log_error(&ctx->logger, "Failed to publish alert to '%s': %s",
                         topic, mosquitto_strerror(rc));
    }

    cJSON_free(payload);
}

static void check_and_publish_alerts(struct mosquitto *mosq, AppContext *ctx,
                                     const Device *device)
{
    if (device->temperature > ctx->config.temp_threshold) {
        publish_alert(mosq, ctx, device->device_id,
                      ALERT_HIGH_TEMPERATURE, device->temperature,
                      device->last_timestamp);
    }

    if (device->humidity > ctx->config.hum_threshold) {
        publish_alert(mosq, ctx, device->device_id,
                      ALERT_HIGH_HUMIDITY, device->humidity,
                      device->last_timestamp);
    }

    if (device->battery < ctx->config.battery_threshold) {
        publish_alert(mosq, ctx, device->device_id,
                      ALERT_LOW_BATTERY, (double)device->battery,
                      device->last_timestamp);
    }
}

static void on_connect(struct mosquitto *mosq, void *userdata, int rc)
{
    AppContext *ctx = (AppContext *)userdata;
    pthread_mutex_lock(&ctx->lock);

    if (rc != 0) {
        logger_log_error(&ctx->logger, "Broker refused connection: %s",
                         mosquitto_connack_string(rc));
        pthread_mutex_unlock(&ctx->lock);
        return;
    }

    logger_log_info(&ctx->logger,
                    "Connected to MQTT broker. Subscribing to '%s' (QoS %d)...",
                    TELEMETRY_TOPIC, ctx->config.qos);

    int sub_rc = mosquitto_subscribe(mosq, NULL, TELEMETRY_TOPIC, ctx->config.qos);
    if (sub_rc != MOSQ_ERR_SUCCESS) {
        logger_log_error(&ctx->logger, "Failed to subscribe to '%s': %s",
                         TELEMETRY_TOPIC, mosquitto_strerror(sub_rc));
    }

    pthread_mutex_unlock(&ctx->lock);
}

static void on_subscribe(struct mosquitto *mosq, void *userdata,
                         int mid, int qos_count, const int *granted_qos)
{
    (void)mosq;
    (void)mid;

    AppContext *ctx = (AppContext *)userdata;
    int granted = (qos_count > 0 && granted_qos != NULL) ? granted_qos[0] : 0;

    pthread_mutex_lock(&ctx->lock);
    logger_log_info(&ctx->logger,
                    "Subscribed to '%s' (granted QoS %d). Waiting for telemetry...\n",
                    TELEMETRY_TOPIC, granted);
    pthread_mutex_unlock(&ctx->lock);
}

static void on_disconnect(struct mosquitto *mosq, void *userdata, int rc)
{
    (void)mosq;
    AppContext *ctx = (AppContext *)userdata;

    pthread_mutex_lock(&ctx->lock);
    if (rc == 0) {
        logger_log_info(&ctx->logger, "Disconnected from MQTT broker.");
    } else {
        logger_log_error(&ctx->logger,
                         "Unexpectedly disconnected from broker (%s). Reconnecting...",
                         mosquitto_strerror(rc));
    }
    pthread_mutex_unlock(&ctx->lock);
}

static void on_message(struct mosquitto *mosq, void *userdata,
                       const struct mosquitto_message *msg)
{
    AppContext *ctx = (AppContext *)userdata;
    if (msg == NULL) {
        return;
    }

    Device reading;
    char err_buf[128];

    if (!telemetry_parse((const char *)msg->payload, (size_t)msg->payloadlen,
                         &reading, err_buf, sizeof(err_buf))) {
        pthread_mutex_lock(&ctx->lock);
        logger_log_error(&ctx->logger, "Ignoring invalid message on '%s': %s",
                         msg->topic != NULL ? msg->topic : "(unknown)", err_buf);
        pthread_mutex_unlock(&ctx->lock);
        return;
    }

    pthread_mutex_lock(&ctx->lock);

    bool was_offline = false;
    Device *stored = device_list_upsert(&ctx->devices, &reading, &was_offline);
    if (stored == NULL) {
        logger_log_error(&ctx->logger, "Out of memory while storing device '%s'",
                         reading.device_id);
        pthread_mutex_unlock(&ctx->lock);
        return;
    }

    if (was_offline) {
        char time_buf[16];
        format_time(stored->last_seen, time_buf, sizeof(time_buf));
        logger_log_info(&ctx->logger, "[%s] INFO [%s]: Device is back ONLINE",
                        time_buf, stored->device_id);
    }

    logger_log_telemetry(&ctx->logger, stored);
    check_and_publish_alerts(mosq, ctx, stored);

    pthread_mutex_unlock(&ctx->lock);
}

typedef struct {
    int passed;
    int failed;
} TestStats;

static void test_check(TestStats *stats, const char *name, bool condition)
{
    if (condition) {
        printf("[PASS] %s\n", name);
        stats->passed++;
    } else {
        printf("[FAIL] %s\n", name);
        stats->failed++;
    }
}

static int run_unit_tests(void)
{
    TestStats stats = {0, 0};
    Device dev;
    char err[128];

    printf("Running telemetry JSON parsing and validation unit tests...\n\n");

    const char *valid_json =
        "{\"device_id\":\"sensor_01\",\"temperature\":24.5,"
        "\"humidity\":56.2,\"battery\":85,\"timestamp\":1794301200}";
    bool ok = telemetry_parse(valid_json, strlen(valid_json), &dev, err, sizeof(err));
    test_check(&stats, "valid telemetry payload parses cleanly",
               ok &&
               strcmp(dev.device_id, "sensor_01") == 0 &&
               fabs(dev.temperature - 24.5) < 1e-6 &&
               fabs(dev.humidity - 56.2) < 1e-6 &&
               dev.battery == 85 &&
               dev.last_timestamp == (time_t)1794301200);

    const char *raw_with_trailing =
        "{\"device_id\":\"sensor_02\",\"temperature\":31.0,"
        "\"humidity\":60.0,\"battery\":40,\"timestamp\":1794301205}GARBAGE";
    size_t valid_len = strlen(raw_with_trailing) - strlen("GARBAGE");
    ok = telemetry_parse(raw_with_trailing, valid_len, &dev, err, sizeof(err));
    test_check(&stats, "non-null-terminated payload respects payload_len",
               ok && strcmp(dev.device_id, "sensor_02") == 0);

    const char *malformed = "{device_id: broken";
    test_check(&stats, "malformed JSON is rejected",
               !telemetry_parse(malformed, strlen(malformed), &dev, err, sizeof(err)));

    test_check(&stats, "NULL payload is rejected",
               !telemetry_parse(NULL, 0, &dev, err, sizeof(err)));
    test_check(&stats, "empty payload is rejected",
               !telemetry_parse("", 0, &dev, err, sizeof(err)));

    const char *array_json = "[1, 2, 3]";
    test_check(&stats, "JSON array root is rejected",
               !telemetry_parse(array_json, strlen(array_json), &dev, err, sizeof(err)));

    const char *missing_temp =
        "{\"device_id\":\"sensor_01\",\"humidity\":50,\"battery\":80,\"timestamp\":1794301200}";
    test_check(&stats, "missing 'temperature' is rejected",
               !telemetry_parse(missing_temp, strlen(missing_temp), &dev, err, sizeof(err)));

    const char *missing_ts =
        "{\"device_id\":\"sensor_01\",\"temperature\":22,\"humidity\":50,\"battery\":80}";
    test_check(&stats, "missing 'timestamp' is rejected",
               !telemetry_parse(missing_ts, strlen(missing_ts), &dev, err, sizeof(err)));

    const char *wrong_type =
        "{\"device_id\":\"sensor_01\",\"temperature\":\"hot\","
        "\"humidity\":50,\"battery\":80,\"timestamp\":1794301200}";
    test_check(&stats, "string 'temperature' is rejected",
               !telemetry_parse(wrong_type, strlen(wrong_type), &dev, err, sizeof(err)));

    const char *wildcard_id =
        "{\"device_id\":\"sensor/+/01\",\"temperature\":22,"
        "\"humidity\":50,\"battery\":80,\"timestamp\":1794301200}";
    test_check(&stats, "device_id with MQTT wildcard/slash is rejected",
               !telemetry_parse(wildcard_id, strlen(wildcard_id), &dev, err, sizeof(err)));

    const char *bad_humidity =
        "{\"device_id\":\"sensor_01\",\"temperature\":22,"
        "\"humidity\":105.0,\"battery\":80,\"timestamp\":1794301200}";
    test_check(&stats, "humidity > 100 is rejected",
               !telemetry_parse(bad_humidity, strlen(bad_humidity), &dev, err, sizeof(err)));

    const char *bad_battery =
        "{\"device_id\":\"sensor_01\",\"temperature\":22,"
        "\"humidity\":50.0,\"battery\":-5,\"timestamp\":1794301200}";
    test_check(&stats, "negative battery is rejected",
               !telemetry_parse(bad_battery, strlen(bad_battery), &dev, err, sizeof(err)));

    const char *bad_timestamp =
        "{\"device_id\":\"sensor_01\",\"temperature\":22,"
        "\"humidity\":50.0,\"battery\":50,\"timestamp\":0}";
    test_check(&stats, "timestamp <= 0 is rejected",
               !telemetry_parse(bad_timestamp, strlen(bad_timestamp), &dev, err, sizeof(err)));

    char *alert_json = telemetry_build_alert_json("sensor_01", ALERT_LOW_BATTERY,
                                                  15.0, (time_t)1794301200);
    bool alert_ok = false;
    if (alert_json != NULL) {
        cJSON *parsed = cJSON_Parse(alert_json);
        if (parsed != NULL) {
            const cJSON *id  = cJSON_GetObjectItemCaseSensitive(parsed, "device_id");
            const cJSON *al  = cJSON_GetObjectItemCaseSensitive(parsed, "alert");
            const cJSON *val = cJSON_GetObjectItemCaseSensitive(parsed, "value");
            const cJSON *ts  = cJSON_GetObjectItemCaseSensitive(parsed, "timestamp");
            alert_ok = cJSON_IsString(id)  && strcmp(id->valuestring, "sensor_01") == 0 &&
                       cJSON_IsString(al)  && strcmp(al->valuestring, ALERT_LOW_BATTERY) == 0 &&
                       cJSON_IsNumber(val) && fabs(val->valuedouble - 15.0) < 1e-6 &&
                       cJSON_IsNumber(ts)  && (time_t)ts->valuedouble == (time_t)1794301200;
            cJSON_Delete(parsed);
        }
        cJSON_free(alert_json);
    }
    test_check(&stats, "alert JSON serialization contains all expected fields", alert_ok);

    printf("\nUnit tests finished: %d passed, %d failed.\n", stats.passed, stats.failed);
    return (stats.failed == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}

static void print_usage(const char *prog_name)
{
    printf("Usage: %s [OPTIONS]\n"
           "\n"
           "MQTT IoT Device Monitor - subscribes to device telemetry, displays\n"
           "readings, tracks device liveness, and publishes threshold alerts.\n"
           "\n"
           "Options:\n"
           "  -H HOST   MQTT broker hostname or IP address (default: %s)\n"
           "  -P PORT   MQTT broker port (default: %d)\n"
           "  -o FILE   Optional file for logging received messages and alerts\n"
           "  -q QOS    MQTT QoS level: 0 or 1 (default: %d)\n"
           "  -T TEMP   High temperature alert threshold in C (default: %.1f)\n"
           "  -M HUM    High humidity alert threshold in %% (default: %.1f)\n"
           "  -B BAT    Low battery alert threshold in %% (default: %d)\n"
           "  -t SEC    Offline timeout in seconds, 0 to disable (default: %d)\n"
           "  -s SEC    Summary display interval in seconds, 0 to disable (default: %d)\n"
           "  -u        Run built-in JSON parsing/validation unit tests and exit\n"
           "  -h        Display this help message and exit\n",
           prog_name,
           DEFAULT_HOST,
           DEFAULT_PORT,
           DEFAULT_QOS,
           DEFAULT_TEMP_THRESHOLD,
           DEFAULT_HUMIDITY_THRESHOLD,
           DEFAULT_BATTERY_THRESHOLD,
           DEFAULT_OFFLINE_TIMEOUT,
           DEFAULT_SUMMARY_INTERVAL);
}

static bool parse_int_range(const char *str, int min_val, int max_val, int *out_val)
{
    char *end = NULL;
    errno = 0;
    long value = strtol(str, &end, 10);

    if (errno != 0 || end == str || *end != '\0' || value < min_val || value > max_val) {
        return false;
    }

    *out_val = (int)value;
    return true;
}

static bool parse_double_range(const char *str, double min_val, double max_val,
                               double *out_val)
{
    char *end = NULL;
    errno = 0;
    double value = strtod(str, &end);

    if (errno != 0 || end == str || *end != '\0' ||
        !isfinite(value) || value < min_val || value > max_val) {
        return false;
    }

    *out_val = value;
    return true;
}

static int parse_args(int argc, char *argv[], AppConfig *config)
{
    config->host              = DEFAULT_HOST;
    config->port              = DEFAULT_PORT;
    config->log_file          = NULL;
    config->qos               = DEFAULT_QOS;
    config->temp_threshold    = DEFAULT_TEMP_THRESHOLD;
    config->hum_threshold     = DEFAULT_HUMIDITY_THRESHOLD;
    config->battery_threshold = DEFAULT_BATTERY_THRESHOLD;
    config->offline_timeout   = DEFAULT_OFFLINE_TIMEOUT;
    config->summary_interval  = DEFAULT_SUMMARY_INTERVAL;
    config->run_tests         = false;

    int opt;
    while ((opt = getopt(argc, argv, "H:P:o:q:T:M:B:t:s:uh")) != -1) {
        switch (opt) {
        case 'H':
            config->host = optarg;
            break;
        case 'P':
            if (!parse_int_range(optarg, 1, 65535, &config->port)) {
                fprintf(stderr, "Error: invalid port '%s' (must be 1..65535)\n", optarg);
                return 1;
            }
            break;
        case 'o':
            config->log_file = optarg;
            break;
        case 'q':
            if (!parse_int_range(optarg, 0, 1, &config->qos)) {
                fprintf(stderr, "Error: invalid QoS '%s' (supported: 0 or 1)\n", optarg);
                return 1;
            }
            break;
        case 'T':
            if (!parse_double_range(optarg, -100.0, 200.0, &config->temp_threshold)) {
                fprintf(stderr, "Error: invalid temperature threshold '%s'\n", optarg);
                return 1;
            }
            break;
        case 'M':
            if (!parse_double_range(optarg, 0.0, 100.0, &config->hum_threshold)) {
                fprintf(stderr, "Error: invalid humidity threshold '%s' (0..100)\n", optarg);
                return 1;
            }
            break;
        case 'B':
            if (!parse_int_range(optarg, 0, 100, &config->battery_threshold)) {
                fprintf(stderr, "Error: invalid battery threshold '%s' (0..100)\n", optarg);
                return 1;
            }
            break;
        case 't':
            if (!parse_int_range(optarg, 0, 86400, &config->offline_timeout)) {
                fprintf(stderr, "Error: invalid offline timeout '%s'\n", optarg);
                return 1;
            }
            break;
        case 's':
            if (!parse_int_range(optarg, 0, 86400, &config->summary_interval)) {
                fprintf(stderr, "Error: invalid summary interval '%s'\n", optarg);
                return 1;
            }
            break;
        case 'u':
            config->run_tests = true;
            break;
        case 'h':
            print_usage(argv[0]);
            return -1;
        default:
            print_usage(argv[0]);
            return 1;
        }
    }

    if (optind < argc) {
        fprintf(stderr, "Error: unexpected argument '%s'\n", argv[optind]);
        print_usage(argv[0]);
        return 1;
    }

    return 0;
}

int main(int argc, char *argv[])
{
    AppConfig config;
    int parse_result = parse_args(argc, argv, &config);
    if (parse_result != 0) {
        return (parse_result < 0) ? EXIT_SUCCESS : EXIT_FAILURE;
    }

    if (config.run_tests) {
        return run_unit_tests();
    }

    setup_signals();

    AppContext ctx;
    ctx.config = config;
    device_list_init(&ctx.devices);

    if (pthread_mutex_init(&ctx.lock, NULL) != 0) {
        fprintf(stderr, "Error: failed to initialize mutex\n");
        device_list_free(&ctx.devices);
        return EXIT_FAILURE;
    }

    if (!logger_init(&ctx.logger, config.log_file)) {
        pthread_mutex_destroy(&ctx.lock);
        device_list_free(&ctx.devices);
        return EXIT_FAILURE;
    }

    mosquitto_lib_init();

    struct mosquitto *mosq = mosquitto_new(NULL, true, &ctx);
    if (mosq == NULL) {
        logger_log_error(&ctx.logger, "Failed to create Mosquitto client instance.");
        logger_close(&ctx.logger);
        pthread_mutex_destroy(&ctx.lock);
        device_list_free(&ctx.devices);
        mosquitto_lib_cleanup();
        return EXIT_FAILURE;
    }

    mosquitto_connect_callback_set(mosq, on_connect);
    mosquitto_disconnect_callback_set(mosq, on_disconnect);
    mosquitto_subscribe_callback_set(mosq, on_subscribe);
    mosquitto_message_callback_set(mosq, on_message);
    mosquitto_reconnect_delay_set(mosq, RECONNECT_MIN_DELAY, RECONNECT_MAX_DELAY, false);

    logger_log_info(&ctx.logger,
                    "Starting IoT Monitor (broker=%s:%d, QoS=%d, "
                    "thresholds: T>%.1fC H>%.1f%% B<%d%%, offline=%ds, summary=%ds)",
                    config.host, config.port, config.qos,
                    config.temp_threshold, config.hum_threshold,
                    config.battery_threshold, config.offline_timeout,
                    config.summary_interval);

    int rc = MOSQ_ERR_SUCCESS;
    while (g_running) {
        rc = mosquitto_connect(mosq, config.host, config.port, MQTT_KEEPALIVE_SEC);
        if (rc == MOSQ_ERR_SUCCESS) {
            break;
        }
        logger_log_error(&ctx.logger,
                         "Connection to %s:%d failed (%s). Retrying in %d seconds...",
                         config.host, config.port, mosquitto_strerror(rc),
                         RECONNECT_MIN_DELAY);
        sleep(RECONNECT_MIN_DELAY);
    }

    bool loop_started = false;
    if (g_running && rc == MOSQ_ERR_SUCCESS) {
        rc = mosquitto_loop_start(mosq);
        if (rc != MOSQ_ERR_SUCCESS) {
            logger_log_error(&ctx.logger, "Failed to start MQTT network loop: %s",
                             mosquitto_strerror(rc));
            g_running = 0;
        } else {
            loop_started = true;
        }
    }

    time_t last_summary = time(NULL);
    while (g_running) {
        sleep(1);
        if (!g_running) {
            break;
        }

        time_t now = time(NULL);
        pthread_mutex_lock(&ctx.lock);
        check_offline_devices(&ctx, now);

        if (config.summary_interval > 0 &&
            (long)difftime(now, last_summary) >= config.summary_interval) {
            logger_log_summary(&ctx.logger, &ctx.devices, now);
            last_summary = now;
        }
        pthread_mutex_unlock(&ctx.lock);
    }

    if (loop_started) {
        mosquitto_unsubscribe(mosq, NULL, TELEMETRY_TOPIC);
        int disc_rc = mosquitto_disconnect(mosq);

        mosquitto_loop_stop(mosq, disc_rc == MOSQ_ERR_NO_CONN);
    }

    logger_log_info(&ctx.logger, "\nShutting down gracefully...");
    logger_log_summary(&ctx.logger, &ctx.devices, time(NULL));

    mosquitto_destroy(mosq);
    mosquitto_lib_cleanup();

    pthread_mutex_destroy(&ctx.lock);
    device_list_free(&ctx.devices);
    logger_close(&ctx.logger);

    return EXIT_SUCCESS;
}
