#include "mqtt_manager.h"

#include <stdio.h>
#include <string.h>

#include "config.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mqtt_client.h"

#include "event_log.h"
#include "ups.h"
#include "wake_on_lan.h"
#include "wifi_manager.h"

#define TAG "MQTT"

#define TOPIC_POWER_STATE    "powerguard/power_state"
#define TOPIC_HOST_STATE     "powerguard/host_state"
#define TOPIC_COUNTDOWN      "powerguard/countdown"
#define TOPIC_LAST_EVENT     "powerguard/last_event"
#define TOPIC_EVENT_LOG      "powerguard/event_log"
#define TOPIC_TOTAL_POWERCUTS "powerguard/total_powercuts"
#define TOPIC_AVAILABILITY   "powerguard/availability"
#define TOPIC_OTA_STATUS     "powerguard/ota_status"

#define TOPIC_CMD_CANCEL     "powerguard/command/cancel_shutdown"
#define TOPIC_CMD_FORCE_WOL  "powerguard/command/force_wol"
#define TOPIC_CMD_FORCE_SHUTDOWN "powerguard/command/force_shutdown"
#define TOPIC_CMD_CLEAR_LOG  "powerguard/command/clear_log"

#define HA_DISCOVERY_PREFIX  "homeassistant"

static esp_mqtt_client_handle_t s_client = NULL;

static char s_device_id[20];

/* Serialises mqtt_publish_event_log(), which shares one static buffer and can
   be called from the MQTT task, the main task and the FreeRTOS timer task. */
static SemaphoreHandle_t s_event_log_publish_lock = NULL;

/* Set once the client has been started, so the IP event handler and the
   already-connected check in mqtt_manager_init() cannot start it twice. */
static bool s_client_started = false;

/* True between MQTT_EVENT_CONNECTED and MQTT_EVENT_DISCONNECTED. Used to drop
   QoS 0 publishes while offline: esp-mqtt does not queue them and logs a
   warning for every one, which would spam the log every second a countdown
   runs before the connection is up. QoS 1 messages are still handed over so
   the client's outbox resends them after a reconnect. */
static bool s_connected = false;

static void build_device_id(void)
{
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    snprintf(s_device_id, sizeof(s_device_id),
             "%02x%02x%02x%02x%02x%02x",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

static void publish(const char *topic, const char *data, int qos, int retain)
{
    if (s_client == NULL)
    {
        return;
    }

    if (qos == 0 && !s_connected)
    {
        return;
    }

    esp_mqtt_client_publish(s_client, topic, data, 0, qos, retain);
}

/* ---------- Home Assistant MQTT Discovery ---------- */

static void publish_ha_discovery_binary_sensor(
    const char *object_id,
    const char *name,
    const char *state_topic,
    const char *device_class,
    const char *payload_on,
    const char *payload_off)
{
    char topic[128];
    char payload[512];

    snprintf(topic, sizeof(topic),
             "%s/binary_sensor/powerguard/%s/config",
             HA_DISCOVERY_PREFIX, object_id);

    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"%s\","
             "\"unique_id\":\"powerguard_%s_%s\","
             "\"state_topic\":\"%s\","
             "\"availability_topic\":\"" TOPIC_AVAILABILITY "\","
             "\"device_class\":\"%s\","
             "\"payload_on\":\"%s\","
             "\"payload_off\":\"%s\","
             "\"device\":{"
             "\"identifiers\":[\"powerguard_%s\"],"
             "\"name\":\"PowerGuard\","
             "\"manufacturer\":\"DIY\","
             "\"model\":\"ESP32 UPS Controller\""
             "}"
             "}",
             name, s_device_id, object_id, state_topic,
             device_class, payload_on, payload_off,
             s_device_id);

    publish(topic, payload, 1, 1);
}

static void publish_ha_discovery_sensor(
    const char *object_id,
    const char *name,
    const char *state_topic,
    const char *icon)
{
    char topic[128];
    char payload[512];

    snprintf(topic, sizeof(topic),
             "%s/sensor/powerguard/%s/config",
             HA_DISCOVERY_PREFIX, object_id);

    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"%s\","
             "\"unique_id\":\"powerguard_%s_%s\","
             "\"state_topic\":\"%s\","
             "\"availability_topic\":\"" TOPIC_AVAILABILITY "\","
             "\"icon\":\"%s\","
             "\"device\":{"
             "\"identifiers\":[\"powerguard_%s\"],"
             "\"name\":\"PowerGuard\","
             "\"manufacturer\":\"DIY\","
             "\"model\":\"ESP32 UPS Controller\""
             "}"
             "}",
             name, s_device_id, object_id, state_topic, icon,
             s_device_id);

    publish(topic, payload, 1, 1);
}

static void publish_ha_discovery_json_sensor(
    const char *object_id,
    const char *name,
    const char *state_topic,
    const char *icon)
{
    char topic[128];
    char payload[768];

    snprintf(topic, sizeof(topic),
             "%s/sensor/powerguard/%s/config",
             HA_DISCOVERY_PREFIX, object_id);

    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"%s\","
             "\"unique_id\":\"powerguard_%s_%s\","
             "\"state_topic\":\"%s\","
             "\"value_template\":\"{{ value_json.events | length }} events\","
             "\"json_attributes_topic\":\"%s\","
             "\"availability_topic\":\"" TOPIC_AVAILABILITY "\","
             "\"icon\":\"%s\","
             "\"device\":{"
             "\"identifiers\":[\"powerguard_%s\"],"
             "\"name\":\"PowerGuard\","
             "\"manufacturer\":\"DIY\","
             "\"model\":\"ESP32 UPS Controller\""
             "}"
             "}",
             name, s_device_id, object_id, state_topic, state_topic, icon,
             s_device_id);

    publish(topic, payload, 1, 1);
}

static void publish_ha_discovery_button(
    const char *object_id,
    const char *name,
    const char *command_topic,
    const char *icon)
{
    char topic[128];
    char payload[512];

    snprintf(topic, sizeof(topic),
             "%s/button/powerguard/%s/config",
             HA_DISCOVERY_PREFIX, object_id);

    snprintf(payload, sizeof(payload),
             "{"
             "\"name\":\"%s\","
             "\"unique_id\":\"powerguard_%s_%s\","
             "\"command_topic\":\"%s\","
             "\"availability_topic\":\"" TOPIC_AVAILABILITY "\","
             "\"icon\":\"%s\","
             "\"device\":{"
             "\"identifiers\":[\"powerguard_%s\"],"
             "\"name\":\"PowerGuard\","
             "\"manufacturer\":\"DIY\","
             "\"model\":\"ESP32 UPS Controller\""
             "}"
             "}",
             name, s_device_id, object_id, command_topic, icon,
             s_device_id);

    publish(topic, payload, 1, 1);
}

static void publish_ha_discovery(void)
{
    publish_ha_discovery_binary_sensor(
        "mains_power", "Mains Power",
        TOPIC_POWER_STATE, "power",
        "online", "lost");

    publish_ha_discovery_binary_sensor(
        "host_online", "Host Online",
        TOPIC_HOST_STATE, "connectivity",
        "up", "down");

    publish_ha_discovery_sensor(
        "shutdown_countdown", "Shutdown Countdown",
        TOPIC_COUNTDOWN, "mdi:timer-alert-outline");

    publish_ha_discovery_sensor(
        "last_event", "Last Event",
        TOPIC_LAST_EVENT, "mdi:message-text-clock-outline");

    publish_ha_discovery_json_sensor(
        "event_log", "Event Log",
        TOPIC_EVENT_LOG, "mdi:math-log");

    publish_ha_discovery_sensor(
        "total_powercuts", "Total Powercuts",
        TOPIC_TOTAL_POWERCUTS, "mdi:flash-off");

    publish_ha_discovery_sensor(
        "ota_status", "OTA Status",
        TOPIC_OTA_STATUS, "mdi:cloud-download-outline");

    publish_ha_discovery_button(
        "cancel_shutdown", "Cancel Shutdown",
        TOPIC_CMD_CANCEL, "mdi:cancel");

    publish_ha_discovery_button(
        "force_wol", "Force Wake-on-LAN",
        TOPIC_CMD_FORCE_WOL, "mdi:power");

    publish_ha_discovery_button(
        "force_shutdown", "Force Shutdown",
        TOPIC_CMD_FORCE_SHUTDOWN, "mdi:power-plug-off");

    publish_ha_discovery_button(
        "clear_log", "Clear Event Log",
        TOPIC_CMD_CLEAR_LOG, "mdi:delete-sweep");

    ESP_LOGI(TAG, "HA discovery payloads published");
}

/* ---------- Command handling ---------- */

static void handle_command(const char *topic, int topic_len)
{
    if (topic_len == (int)strlen(TOPIC_CMD_CANCEL) &&
        strncmp(topic, TOPIC_CMD_CANCEL, topic_len) == 0)
    {
        ESP_LOGI(TAG, "Received cancel_shutdown command via MQTT");
        ups_cancel_countdown();
        return;
    }

    if (topic_len == (int)strlen(TOPIC_CMD_FORCE_WOL) &&
        strncmp(topic, TOPIC_CMD_FORCE_WOL, topic_len) == 0)
    {
        ESP_LOGI(TAG, "Received force_wol command via MQTT");
        wake_on_lan_send(g_ups_config.wake_mac);
        return;
    }

    if (topic_len == (int)strlen(TOPIC_CMD_FORCE_SHUTDOWN) &&
        strncmp(topic, TOPIC_CMD_FORCE_SHUTDOWN, topic_len) == 0)
    {
        ESP_LOGI(TAG, "Received force_shutdown command via MQTT");
        ups_force_shutdown();
        return;
    }

    if (topic_len == (int)strlen(TOPIC_CMD_CLEAR_LOG) &&
        strncmp(topic, TOPIC_CMD_CLEAR_LOG, topic_len) == 0)
    {
        ESP_LOGI(TAG, "Received clear_log command via MQTT");
        event_log_clear();
        mqtt_publish_event_log();
        return;
    }

    ESP_LOGW(TAG, "Unknown command topic");
}

/* ---------- MQTT event handler ---------- */

static void mqtt_event_handler(void *handler_args,
                                esp_event_base_t base,
                                int32_t event_id,
                                void *event_data)
{
    (void)handler_args;
    (void)base;

    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch (event_id)
    {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "Connected to MQTT broker");
        s_connected = true;

        publish(TOPIC_AVAILABILITY, "online", 1, 1);

        esp_mqtt_client_subscribe(s_client, TOPIC_CMD_CANCEL, 1);
        esp_mqtt_client_subscribe(s_client, TOPIC_CMD_FORCE_WOL, 1);
        esp_mqtt_client_subscribe(s_client, TOPIC_CMD_FORCE_SHUTDOWN, 1);
        esp_mqtt_client_subscribe(s_client, TOPIC_CMD_CLEAR_LOG, 1);

        publish_ha_discovery();
        ups_publish_current_state();
        mqtt_publish_event_log();
        mqtt_publish_powercut_count();
        break;

    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Disconnected from MQTT broker");
        s_connected = false;
        break;

    case MQTT_EVENT_SUBSCRIBED:
        ESP_LOGI(TAG, "Subscribed, msg_id=%d", event->msg_id);
        break;

    case MQTT_EVENT_DATA:
        handle_command(event->topic, event->topic_len);
        break;

    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTT error event");
        break;

    default:
        break;
    }
}

/* Starts the MQTT client the first time Wi-Fi has an IP. Starting it earlier
   only produces "Host is unreachable" transport errors, because there is no
   route to the broker yet, and then a 10 s reconnect wait before the first
   real attempt. esp-mqtt retries by itself after that, so one start is enough. */
static void start_client_once(void)
{
    if (s_client == NULL || s_client_started)
    {
        return;
    }

    if (esp_mqtt_client_start(s_client) != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to start MQTT client");
        return;
    }

    s_client_started = true;
    ESP_LOGI(TAG, "MQTT client started");
}

static void mqtt_ip_event_handler(void *arg,
                                  esp_event_base_t base,
                                  int32_t event_id,
                                  void *event_data)
{
    (void)arg;
    (void)event_data;

    if (base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
    {
        start_client_once();
    }
}

/* ---------- Public API ---------- */

void mqtt_manager_init(void)
{
    build_device_id();

    s_event_log_publish_lock = xSemaphoreCreateMutex();
    configASSERT(s_event_log_publish_lock != NULL);

    char uri[64];
    snprintf(uri, sizeof(uri), "%s:%lu",
             g_ups_config.mqtt_broker_url,
             (unsigned long)g_ups_config.mqtt_port);

    const esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = uri,
        .credentials.username = g_ups_config.mqtt_username,
        .credentials.authentication.password = g_ups_config.mqtt_password,
        .session.last_will = {
            .topic = TOPIC_AVAILABILITY,
            .msg = "offline",
            .msg_len = 7,
            .qos = 1,
            .retain = 1,
        },
    };

    s_client = esp_mqtt_client_init(&mqtt_cfg);
    if (s_client == NULL)
    {
        ESP_LOGE(TAG, "Failed to create MQTT client");
        return;
    }

    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID,
                                   mqtt_event_handler, NULL);

    /* Wait for an IP before starting: on boot Wi-Fi is still associating and
       an early connect attempt fails with "Host is unreachable". Start now
       only if Wi-Fi happened to come up while this function was running. */
    esp_err_t err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                               mqtt_ip_event_handler, NULL);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "Failed to register IP event handler: %s; starting MQTT now",
                 esp_err_to_name(err));
        start_client_once();
    }
    else if (wifi_manager_is_connected())
    {
        start_client_once();
    }
    else
    {
        ESP_LOGI(TAG, "MQTT client waiting for Wi-Fi, broker=%s", uri);
    }
}

void mqtt_publish_power_state(const char *state)
{
    publish(TOPIC_POWER_STATE, state, 1, 1);
}

void mqtt_publish_host_state(const char *state)
{
    publish(TOPIC_HOST_STATE, state, 1, 1);
}

void mqtt_publish_countdown(const char *value)
{
    publish(TOPIC_COUNTDOWN, value, 0, 0);
}

void mqtt_publish_last_event(const char *text)
{
    publish(TOPIC_LAST_EVENT, text, 1, 1);
}

void mqtt_publish_event_log(void)
{
    if (s_event_log_publish_lock == NULL)
    {
        return;
    }

    if (xSemaphoreTake(s_event_log_publish_lock, pdMS_TO_TICKS(200)) != pdTRUE)
    {
        ESP_LOGW(TAG, "Event log publish: mutex timeout, skipped");
        return;
    }

    /* Sized for the worst case of 30 events each carrying an optional "x" and
       a 26-character "ts": about 2.4 KB. At 2048 the tail of the array would
       silently not fit and events would be dropped from the payload. */
    static char log_buf[4096];
    int len = event_log_format_json(log_buf, sizeof(log_buf));
    if (len > 0)
    {
        publish(TOPIC_EVENT_LOG, log_buf, 1, 1);
        ESP_LOGI(TAG, "Event log published (%d bytes)", len);
    }

    xSemaphoreGive(s_event_log_publish_lock);
}

void mqtt_publish_powercut_count(void)
{
    char payload[16];
    snprintf(payload, sizeof(payload), "%lu", (unsigned long)event_log_get_powercut_count());
    publish(TOPIC_TOTAL_POWERCUTS, payload, 1, 1);
}

void mqtt_publish_ota_status(const char *state)
{
    publish(TOPIC_OTA_STATUS, state, 1, 1);
}
