// Aeria - low-power sensor node in plain C (ESP-IDF APIs only).
//
// Cycle: wake up -> read the dust sensor -> Wi-Fi -> one MQTT message (QoS 1) -> deep sleep.
// Publishes the same JSON as the simulator on aeria/sensors/<SENSOR_ID>/measurements.
//
// Sensor: Sharp GP2Y1010AU0F optical dust sensor (analog). In Wokwi a potentiometer plays its
// output. Real wiring: Vo -> 10k/10k divider -> GPIO34, LED drive (via PNP, active low) -> GPIO25.
//
// Builds two ways:  idf.py build (ESP-IDF >= 5.2)  or  wokwi.com web editor (see ../wokwi/).

#define LOG_LOCAL_LEVEL ESP_LOG_INFO         // the Arduino core compiles logs out by default
#include <stdio.h>
#include <stdbool.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "esp_sleep.h"
#include "esp_rom_sys.h"
#include "nvs_flash.h"
#include "mqtt_client.h"
#include "driver/gpio.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"

// ---- Configuration (override with -D at build time) ------------------------------------
#ifndef WIFI_SSID
#define WIFI_SSID "Wokwi-GUEST"              // Wokwi's simulated access point, no password
#define WIFI_CHANNEL 6                       // Wokwi's AP channel: skips the scan
#endif
#ifndef WIFI_CHANNEL
#define WIFI_CHANNEL 0                       // real AP: scan all channels
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD ""
#endif
#ifndef MQTT_URI
#define MQTT_URI "mqtt://broker.hivemq.com:1883"
#endif
#ifndef MQTT_PASSWORD
#define MQTT_PASSWORD ""                     // username = SENSOR_ID (broker ACL, module 1)
#endif
#ifndef SENSOR_ID
#define SENSOR_ID "WOKWI-001"
#endif
#define SENSOR_NAME "Wokwi - capteur simule"
#define SENSOR_LAT 49.4938
#define SENSOR_LON 0.1077
#define SENSOR_ENV "urban"

#ifndef SLEEP_SECONDS
#define SLEEP_SECONDS 60
#endif
#define WIFI_TIMEOUT_MS 15000                // give up and sleep: never drain the battery on a dead AP
#define MQTT_TIMEOUT_MS 10000

// GP2Y1010 calibration: output voltage in clean air (measure it per sensor) and sensitivity
// 0.5 V per 0.1 mg/m3 => 200 ug/m3 per volt. Linear only up to ~500 ug/m3 (datasheet).
#define DUST_LED_GPIO GPIO_NUM_25
#define DUST_ADC_CHANNEL ADC_CHANNEL_6       // GPIO34
#define DUST_DIVIDER 2.0f                    // 10k/10k divider: sensor output exceeds 3.3 V
#define DUST_VOC_V 0.6f
#define DUST_UG_PER_V 200.0f
#define DUST_MAX_UG 500.0f
#define DUST_SAMPLES 10
// ----------------------------------------------------------------------------------------

static const char *TAG = "aeria";

// Survives deep sleep (RTC slow memory); reset on power loss.
static RTC_DATA_ATTR uint32_t boot_count;
static RTC_DATA_ATTR bool described;

#define WIFI_UP BIT0
#define MQTT_UP BIT1
#define MQTT_SENT BIT2
static EventGroupHandle_t events;

static float read_dust_ugm3(void)
{
    adc_oneshot_unit_handle_t adc;
    adc_oneshot_unit_init_cfg_t unit = {.unit_id = ADC_UNIT_1};
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&unit, &adc));
    adc_oneshot_chan_cfg_t chan = {.atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_12};
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc, DUST_ADC_CHANNEL, &chan));

    // eFuse calibration; boards without it (and the simulator) fall back to a linear mapping.
    adc_cali_handle_t cali = NULL;
    adc_cali_line_fitting_config_t cc = {.unit_id = ADC_UNIT_1, .atten = ADC_ATTEN_DB_12,
                                         .bitwidth = ADC_BITWIDTH_12};
    if (adc_cali_create_scheme_line_fitting(&cc, &cali) != ESP_OK) cali = NULL;

    gpio_hold_dis(DUST_LED_GPIO);
    gpio_set_direction(DUST_LED_GPIO, GPIO_MODE_OUTPUT);

    // Datasheet pulse: LED on, sample after 280 us, LED off after 320 us, 10 ms period.
    float sum_v = 0;
    for (int i = 0; i < DUST_SAMPLES; i++) {
        int raw, mv;
        gpio_set_level(DUST_LED_GPIO, 0);
        esp_rom_delay_us(280);
        adc_oneshot_read(adc, DUST_ADC_CHANNEL, &raw);
        esp_rom_delay_us(40);
        gpio_set_level(DUST_LED_GPIO, 1);
        if (!cali || adc_cali_raw_to_voltage(cali, raw, &mv) != ESP_OK) mv = raw * 3300 / 4095;
        sum_v += mv / 1000.0f * DUST_DIVIDER;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    // LED kept off during deep sleep (a floating pin would light it and drain the battery).
    gpio_hold_en(DUST_LED_GPIO);
    gpio_deep_sleep_hold_en();

    if (cali) adc_cali_delete_scheme_line_fitting(cali);
    adc_oneshot_del_unit(adc);

    float ug = (sum_v / DUST_SAMPLES - DUST_VOC_V) * DUST_UG_PER_V;
    return ug < 0 ? 0 : ug > DUST_MAX_UG ? DUST_MAX_UG : ug;
}

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED))
        esp_wifi_connect();
    else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP)
        xEventGroupSetBits(events, WIFI_UP);
}

static void on_mqtt(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == MQTT_EVENT_CONNECTED) xEventGroupSetBits(events, MQTT_UP);
    else if (id == MQTT_EVENT_PUBLISHED) xEventGroupSetBits(events, MQTT_SENT);
}

static bool wifi_up(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    esp_netif_init();
    esp_event_loop_create_default();   // ESP_ERR_INVALID_STATE if the Arduino core made it: fine
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, NULL);

    wifi_config_t cfg = {.sta = {.ssid = WIFI_SSID, .password = WIFI_PASSWORD, .channel = WIFI_CHANNEL}};
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    esp_wifi_start();
    return xEventGroupWaitBits(events, WIFI_UP, pdFALSE, pdTRUE, pdMS_TO_TICKS(WIFI_TIMEOUT_MS)) & WIFI_UP;
}

static void sync_clock_once(void)
{
    // The RTC keeps time through deep sleep: NTP is only needed after a power-on.
    if (time(NULL) > 1704067200) return;   // already after 2024-01-01
    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&cfg);
    if (esp_netif_sntp_sync_wait(pdMS_TO_TICKS(10000)) != ESP_OK) ESP_LOGW(TAG, "NTP sync failed");
    esp_netif_sntp_deinit();
}

static bool publish(float pm25)
{
    char ts[25], json[320];
    time_t now = time(NULL);
    struct tm utc;
    gmtime_r(&now, &utc);
    strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%SZ", &utc);

    int n = snprintf(json, sizeof json, "{\"sensorId\":\"%s\",\"ts\":\"%s\",\"pm25\":%.1f", SENSOR_ID, ts, pm25);
    if (!described)   // descriptive fields only in the first message after power-on
        n += snprintf(json + n, sizeof json - n, ",\"name\":\"%s\",\"lat\":%.4f,\"lon\":%.4f,\"env\":\"%s\"",
                      SENSOR_NAME, SENSOR_LAT, SENSOR_LON, SENSOR_ENV);
    snprintf(json + n, sizeof json - n, "}");

    esp_mqtt_client_config_t cfg = {
        .broker.address.uri = MQTT_URI,
        .credentials = {.client_id = SENSOR_ID, .username = SENSOR_ID,
                        .authentication.password = MQTT_PASSWORD},
    };
    esp_mqtt_client_handle_t client = esp_mqtt_client_init(&cfg);
    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, on_mqtt, NULL);
    esp_mqtt_client_start(client);

    bool ok = false;
    if (xEventGroupWaitBits(events, MQTT_UP, pdFALSE, pdTRUE, pdMS_TO_TICKS(MQTT_TIMEOUT_MS)) & MQTT_UP) {
        esp_mqtt_client_publish(client, "aeria/sensors/" SENSOR_ID "/measurements", json, 0, 1, 0);
        // Wait for the broker's PUBACK: sleeping earlier would lose the message.
        ok = xEventGroupWaitBits(events, MQTT_SENT, pdFALSE, pdTRUE, pdMS_TO_TICKS(MQTT_TIMEOUT_MS)) & MQTT_SENT;
    }
    ESP_LOGI(TAG, "%s %s", ok ? "published" : "NOT published", json);
    esp_mqtt_client_stop(client);
    esp_mqtt_client_destroy(client);
    return ok;
}

void aeria_node_run(void)
{
    esp_log_level_set(TAG, ESP_LOG_INFO);
    boot_count++;
    ESP_LOGI(TAG, "boot %lu, wakeup cause %d", (unsigned long)boot_count, esp_sleep_get_wakeup_cause());
    events = xEventGroupCreate();

    // Read before the radio starts: Wi-Fi current peaks disturb the ADC.
    float pm25 = read_dust_ugm3();
    ESP_LOGI(TAG, "dust %.1f ug/m3", pm25);

    if (wifi_up()) {
        sync_clock_once();
        // Without a valid clock the backend rejects the reading (ts too old): save the radio time.
        if (time(NULL) < 1704067200) ESP_LOGW(TAG, "no valid time, reading dropped");
        else if (publish(pm25)) described = true;
    } else {
        // shortcut: the reading is dropped when offline; buffer it in RTC memory if gaps matter.
        ESP_LOGW(TAG, "Wi-Fi unavailable, reading dropped");
    }
    // Unregister first: otherwise the disconnect raised by esp_wifi_stop() triggers a reconnect
    // that races with esp_deep_sleep_start().
    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi);
    esp_wifi_disconnect();
    esp_wifi_stop();
    esp_wifi_deinit();

    ESP_LOGI(TAG, "deep sleep %d s", SLEEP_SECONDS);
    esp_sleep_enable_timer_wakeup((uint64_t)SLEEP_SECONDS * 1000000ULL);
    esp_deep_sleep_start();
}

#ifndef ARDUINO   // the Arduino core (wokwi.com web editor) defines its own app_main
void app_main(void)
{
    aeria_node_run();
}
#endif
