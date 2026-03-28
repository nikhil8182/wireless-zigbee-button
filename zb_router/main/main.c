/*
 * Zigbee Router (Range Extender)
 * - Joins the coordinator's network and relays packets for distant end devices
 * - LED: white=boot, blue=searching, green=joined, yellow=relaying, blink red=disconnected
 * - Must stay always-on (USB/5V powered) — routers cannot sleep
 * - The ZBOSS stack handles mesh routing automatically once joined
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "led_strip.h"
#include "ha/esp_zigbee_ha_standard.h"
#include "esp_zigbee_core.h"
#include "esp_ieee802154.h"
#include "zcl_utility.h"

/* ─── Config ─── */
#define RGB_LED_GPIO        8
#define INSTALLCODE_POLICY  false
#define HA_LIGHT_EP         10   /* Same endpoint as coordinator — forwards on/off */
#define ZB_CHANNEL_MASK     ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK
#define MAX_CHILDREN        10   /* End devices this router can parent */

#define ESP_MANUFACTURER_NAME "\x09""ESPRESSIF"
#define ESP_MODEL_IDENTIFIER  "\x07"CONFIG_IDF_TARGET

static const char *TAG = "ZB_ROUTER";
static led_strip_handle_t led = NULL;
static volatile bool network_joined = false;
static volatile bool blink_active = false;
static volatile bool steering_in_progress = false;
static int64_t last_activity = 0;

/* ─── LED ─── */
static void led_set(uint8_t r, uint8_t g, uint8_t b)
{
    if (led) {
        led_strip_set_pixel(led, 0, r, g, b);
        led_strip_refresh(led);
    }
}

/* ─── Blink task: blinks red when disconnected ─── */
static void blink_task(void *pvParameters)
{
    bool on = false;
    while (1) {
        if (blink_active && !network_joined) {
            on = !on;
            led_set(on ? 50 : 0, 0, 0);
            vTaskDelay(400 / portTICK_PERIOD_MS);
        } else {
            on = false;
            vTaskDelay(200 / portTICK_PERIOD_MS);
        }
    }
}

/* ─── Activity flash: brief yellow when relaying traffic ─── */
static void flash_relay(void)
{
    last_activity = esp_timer_get_time();
    led_set(50, 30, 0); /* Yellow = relaying */
}

/* ─── Zigbee attribute handler (receives on/off commands passing through) ─── */
static esp_err_t zb_attribute_handler(const esp_zb_zcl_set_attr_value_message_t *message)
{
    ESP_RETURN_ON_FALSE(message, ESP_FAIL, TAG, "Empty message");
    ESP_RETURN_ON_FALSE(message->info.status == ESP_ZB_ZCL_STATUS_SUCCESS, ESP_ERR_INVALID_ARG, TAG,
                        "Error status(%d)", message->info.status);

    if (message->info.dst_endpoint == HA_LIGHT_EP &&
        message->info.cluster == ESP_ZB_ZCL_CLUSTER_ID_ON_OFF) {
        ESP_LOGI(TAG, "On/Off command relayed through router");
        flash_relay();
    }
    return ESP_OK;
}

static esp_err_t zb_action_handler(esp_zb_core_action_callback_id_t callback_id, const void *message)
{
    last_activity = esp_timer_get_time();
    if (callback_id == ESP_ZB_CORE_SET_ATTR_VALUE_CB_ID) {
        return zb_attribute_handler((esp_zb_zcl_set_attr_value_message_t *)message);
    }
    return ESP_OK;
}

/* ─── Retry steering via Zigbee scheduler (thread-safe) ─── */
static void retry_steering_alarm(uint8_t mode_mask)
{
    if (!steering_in_progress) {
        steering_in_progress = true;
        ESP_LOGI(TAG, "Retrying network join...");
        esp_zb_bdb_start_top_level_commissioning(mode_mask);
    }
}

/* ─── Zigbee signal handler ─── */
void esp_zb_app_signal_handler(esp_zb_app_signal_t *signal_struct)
{
    uint32_t *p_sg_p = signal_struct->p_app_signal;
    esp_err_t err_status = signal_struct->esp_err_status;
    esp_zb_app_signal_type_t sig_type = *p_sg_p;

    switch (sig_type) {
    case ESP_ZB_ZDO_SIGNAL_SKIP_STARTUP:
        esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_INITIALIZATION);
        break;

    case ESP_ZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case ESP_ZB_BDB_SIGNAL_DEVICE_REBOOT:
        if (err_status != ESP_OK) {
            ESP_LOGE(TAG, "Zigbee stack init failed: %s", esp_err_to_name(err_status));
            blink_active = true;
            break;
        }
        /* Always do fresh join to avoid stale credentials */
        if (!esp_zb_bdb_is_factory_new()) {
            ESP_LOGI(TAG, "Already has network info, reopening...");
            network_joined = true;
            blink_active = false;
            led_set(0, 50, 0); /* Green = connected */

            /* Open network so children can join through us */
            esp_zb_bdb_open_network(254);
            break;
        }
        ESP_LOGI(TAG, "Searching for coordinator...");
        led_set(0, 0, 50); /* Blue = searching */
        steering_in_progress = true;
        esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);
        break;

    case ESP_ZB_BDB_SIGNAL_STEERING:
        steering_in_progress = false;
        if (err_status == ESP_OK) {
            ESP_LOGI(TAG, "Joined network! PAN:0x%04hx Ch:%d Addr:0x%04hx",
                     esp_zb_get_pan_id(), esp_zb_get_current_channel(), esp_zb_get_short_address());
            network_joined = true;
            blink_active = false;
            led_set(0, 50, 0); /* Green = joined */

            /* Open network so end devices can join through this router */
            esp_zb_bdb_open_network(254);
            ESP_LOGI(TAG, "Network open — end devices can join through this router");
        } else {
            ESP_LOGW(TAG, "Join failed (status: %s), retry in 3s", esp_err_to_name(err_status));
            blink_active = true;
            network_joined = false;
            esp_zb_scheduler_alarm((esp_zb_callback_t)retry_steering_alarm,
                                   ESP_ZB_BDB_MODE_NETWORK_STEERING, 3000);
        }
        break;

    case ESP_ZB_ZDO_SIGNAL_DEVICE_ANNCE: {
        /* A child device joined through us */
        esp_zb_zdo_signal_device_annce_params_t *dev =
            (esp_zb_zdo_signal_device_annce_params_t *)esp_zb_app_signal_get_params(p_sg_p);
        ESP_LOGI(TAG, "Child device joined via router: 0x%04hx", dev->device_short_addr);
        flash_relay();

        /* Keep network open */
        esp_zb_bdb_open_network(254);
        break;
    }

    case ESP_ZB_ZDO_SIGNAL_LEAVE:
        ESP_LOGW(TAG, "Left network! Will rejoin in 3s...");
        network_joined = false;
        blink_active = true;
        esp_zb_scheduler_alarm((esp_zb_callback_t)retry_steering_alarm,
                               ESP_ZB_BDB_MODE_NETWORK_STEERING, 3000);
        break;

    case ESP_ZB_NWK_SIGNAL_PERMIT_JOIN_STATUS:
        break;

    default:
        ESP_LOGD(TAG, "Signal: %s (0x%x) status: %s",
                 esp_zb_zdo_signal_to_string(sig_type), sig_type, esp_err_to_name(err_status));
        break;
    }
}

/* ─── Status / watchdog task ─── */
static void status_task(void *pvParameters)
{
    vTaskDelay(10000 / portTICK_PERIOD_MS);
    while (1) {
        if (network_joined) {
            /* Return to green after relay flash */
            int64_t since_activity = (esp_timer_get_time() - last_activity) / 1000000;
            if (since_activity > 2) {
                led_set(0, 50, 0); /* Back to green */
            }

            ESP_LOGI(TAG, "Router OK — PAN:0x%04hx Ch:%d Addr:0x%04hx RSSI:%d LQI:%d",
                     esp_zb_get_pan_id(), esp_zb_get_current_channel(),
                     esp_zb_get_short_address(),
                     esp_ieee802154_get_recent_rssi(),
                     esp_ieee802154_get_recent_lqi());

            /* Keep network open for children */
            esp_zb_lock_acquire(portMAX_DELAY);
            esp_zb_bdb_open_network(254);
            esp_zb_lock_release();

        } else if (!steering_in_progress) {
            ESP_LOGW(TAG, "Not connected, triggering rejoin");
            blink_active = true;
            esp_zb_lock_acquire(portMAX_DELAY);
            esp_zb_scheduler_alarm((esp_zb_callback_t)retry_steering_alarm,
                                   ESP_ZB_BDB_MODE_NETWORK_STEERING, 100);
            esp_zb_lock_release();
        }

        vTaskDelay(10000 / portTICK_PERIOD_MS);
    }
}

/* ─── Zigbee task ─── */
static void esp_zb_task(void *pvParameters)
{
    esp_zb_cfg_t cfg = {
        .esp_zb_role = ESP_ZB_DEVICE_TYPE_ROUTER,
        .install_code_policy = INSTALLCODE_POLICY,
        .nwk_cfg.zczr_cfg = { .max_children = MAX_CHILDREN },
    };
    esp_zb_init(&cfg);

    /*
     * Register as an on/off light on the same endpoint as the coordinator.
     * This lets the router participate in the on/off cluster —
     * the stack will route toggle commands through us to the coordinator.
     */
    esp_zb_on_off_light_cfg_t light_cfg = ESP_ZB_DEFAULT_ON_OFF_LIGHT_CONFIG();
    esp_zb_ep_list_t *ep = esp_zb_on_off_light_ep_create(HA_LIGHT_EP, &light_cfg);
    zcl_basic_manufacturer_info_t info = {
        .manufacturer_name = ESP_MANUFACTURER_NAME,
        .model_identifier = ESP_MODEL_IDENTIFIER,
    };
    esp_zcl_utility_add_ep_basic_manufacturer_info(ep, HA_LIGHT_EP, &info);
    esp_zb_device_register(ep);
    esp_zb_core_action_handler_register(zb_action_handler);
    esp_zb_set_primary_network_channel_set(ZB_CHANNEL_MASK);
    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_stack_main_loop();
}

void app_main(void)
{
    /* Init LED — white = booting */
    led_strip_config_t strip_cfg = { .strip_gpio_num = RGB_LED_GPIO, .max_leds = 1 };
    led_strip_rmt_config_t rmt_cfg = { .resolution_hz = 10 * 1000 * 1000 };
    led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &led);
    led_set(50, 50, 50);

    ESP_LOGI(TAG, "Zigbee Router — range extender starting...");

    esp_zb_platform_config_t config = {
        .radio_config = { .radio_mode = ZB_RADIO_MODE_NATIVE },
        .host_config = { .host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE },
    };
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_zb_platform_config(&config));

    xTaskCreate(blink_task, "blink", 2048, NULL, 3, NULL);
    xTaskCreate(status_task, "status", 4096, NULL, 4, NULL);
    xTaskCreate(esp_zb_task, "Zigbee_main", 4096, NULL, 5, NULL);
}
