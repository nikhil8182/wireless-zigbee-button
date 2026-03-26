/*
 * Zigbee Switch (End Device)
 * - Press BOOT button → sends on/off toggle to coordinator
 * - LED: white=boot, blue=searching, green=connected, blink red=disconnected
 * - Auto-reconnects if hub goes out of range and comes back
 * - Heartbeat keeps connection alive via Zigbee keep-alive (stack-managed)
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_check.h"
#include "nvs_flash.h"
#include "led_strip.h"
#include "ha/esp_zigbee_ha_standard.h"
#include "esp_zigbee_core.h"
#include "switch_driver.h"
#include "zcl_utility.h"

/* ─── Config ─── */
#define RGB_LED_GPIO        8
#define INSTALLCODE_POLICY  false
#define HA_SWITCH_EP        1
#define ZB_CHANNEL_MASK     ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK
#define KEEPALIVE_MS        10000   /* Zigbee stack keep-alive interval */

#define ESP_MANUFACTURER_NAME "\x09""ESPRESSIF"
#define ESP_MODEL_IDENTIFIER  "\x07"CONFIG_IDF_TARGET

static const char *TAG = "ZB_SWITCH";

/* ─── State (only written from Zigbee thread except led which is atomic-safe) ─── */
static led_strip_handle_t led_handle = NULL;
static volatile bool hub_connected = false;
static volatile bool blink_active = false;
static volatile bool steering_in_progress = false;

/* ─── LED (safe to call from any thread) ─── */
static void led_set(uint8_t r, uint8_t g, uint8_t b)
{
    if (led_handle) {
        led_strip_set_pixel(led_handle, 0, r, g, b);
        led_strip_refresh(led_handle);
    }
}

/* ─── Blink task: blinks red when disconnected ─── */
static void blink_task(void *pvParameters)
{
    bool on = false;
    while (1) {
        if (blink_active && !hub_connected) {
            on = !on;
            if (on) {
                led_set(50, 0, 0);
            } else {
                led_set(0, 0, 0);
            }
            vTaskDelay(400 / portTICK_PERIOD_MS);
        } else {
            on = false;
            vTaskDelay(200 / portTICK_PERIOD_MS);
        }
    }
}

/* ─── Button handler: send toggle over Zigbee ─── */
static switch_func_pair_t button_func_pair[] = {
    {GPIO_NUM_9, SWITCH_ONOFF_TOGGLE_CONTROL}
};

static void button_handler(switch_func_pair_t *pair)
{
    if (pair->func != SWITCH_ONOFF_TOGGLE_CONTROL) {
        return;
    }

    esp_zb_zcl_on_off_cmd_t cmd_req;
    memset(&cmd_req, 0, sizeof(cmd_req));
    cmd_req.zcl_basic_cmd.src_endpoint = HA_SWITCH_EP;
    cmd_req.address_mode = ESP_ZB_APS_ADDR_MODE_DST_ADDR_ENDP_NOT_PRESENT;
    cmd_req.on_off_cmd_id = ESP_ZB_ZCL_CMD_ON_OFF_TOGGLE_ID;

    esp_zb_lock_acquire(portMAX_DELAY);
    esp_zb_zcl_on_off_cmd_req(&cmd_req);
    esp_zb_lock_release();

    ESP_LOGI(TAG, "TOGGLE sent");

    /* Brief white flash */
    led_set(50, 50, 50);
    vTaskDelay(100 / portTICK_PERIOD_MS);
    if (hub_connected) {
        led_set(0, 50, 0);
    }
}

static esp_err_t deferred_driver_init(void)
{
    ESP_RETURN_ON_FALSE(switch_driver_init(button_func_pair, 1, button_handler),
                        ESP_FAIL, TAG, "Switch driver init failed");
    return ESP_OK;
}

/* ─── Bind to coordinator's light endpoint ─── */
typedef struct {
    esp_zb_ieee_addr_t ieee_addr;
    uint8_t endpoint;
    uint16_t short_addr;
} light_params_t;

static void bind_cb(esp_zb_zdp_status_t zdo_status, void *user_ctx)
{
    if (user_ctx) {
        light_params_t *l = (light_params_t *)user_ctx;
        if (zdo_status == ESP_ZB_ZDP_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "Bound to hub 0x%04x ep:%d — READY", l->short_addr, l->endpoint);
            hub_connected = true;
            blink_active = false;
            led_set(0, 50, 0); /* Green = connected */
        } else {
            ESP_LOGW(TAG, "Bind failed (status:%d), will retry on next cycle", zdo_status);
        }
        free(l);
    }
}

static void find_cb(esp_zb_zdp_status_t zdo_status, uint16_t addr, uint8_t endpoint, void *user_ctx)
{
    if (zdo_status != ESP_ZB_ZDP_STATUS_SUCCESS) {
        ESP_LOGW(TAG, "Hub light endpoint not found (status:%d)", zdo_status);
        return;
    }

    ESP_LOGI(TAG, "Found hub light at 0x%04x ep:%d, binding...", addr, endpoint);

    light_params_t *l = malloc(sizeof(light_params_t));
    if (!l) {
        ESP_LOGE(TAG, "Out of memory for bind request");
        return;
    }
    l->endpoint = endpoint;
    l->short_addr = addr;
    esp_zb_ieee_address_by_short(addr, l->ieee_addr);

    esp_zb_zdo_bind_req_param_t bind_req;
    memset(&bind_req, 0, sizeof(bind_req));
    esp_zb_get_long_address(bind_req.src_address);
    bind_req.src_endp = HA_SWITCH_EP;
    bind_req.cluster_id = ESP_ZB_ZCL_CLUSTER_ID_ON_OFF;
    bind_req.dst_addr_mode = ESP_ZB_ZDO_BIND_DST_ADDR_MODE_64_BIT_EXTENDED;
    memcpy(bind_req.dst_address_u.addr_long, l->ieee_addr, sizeof(esp_zb_ieee_addr_t));
    bind_req.dst_endp = endpoint;
    bind_req.req_dst_addr = esp_zb_get_short_address();

    esp_zb_zdo_device_bind_req(&bind_req, bind_cb, (void *)l);
}

static void find_and_bind_hub(void)
{
    esp_zb_zdo_match_desc_req_param_t req;
    memset(&req, 0, sizeof(req));
    req.dst_nwk_addr = 0x0000;
    req.addr_of_interest = 0x0000;
    esp_zb_zdo_find_on_off_light(&req, find_cb, NULL);
}

/* ─── Retry steering via Zigbee scheduler (thread-safe) ─── */
static void retry_steering_alarm(uint8_t mode_mask)
{
    if (!steering_in_progress) {
        steering_in_progress = true;
        ESP_LOGI(TAG, "Retrying network steering...");
        esp_zb_bdb_start_top_level_commissioning(mode_mask);
    }
}

/* ─── Zigbee signal handler (runs in Zigbee thread) ─── */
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
        deferred_driver_init();
        /* Always do fresh join — no stale credentials */
        if (!esp_zb_bdb_is_factory_new()) {
            ESP_LOGI(TAG, "Clearing old network, will rejoin fresh...");
            esp_zb_factory_reset();
        }
        ESP_LOGI(TAG, "Searching for hub...");
        led_set(0, 0, 50); /* Blue = searching */
        steering_in_progress = true;
        esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);
        break;

    case ESP_ZB_BDB_SIGNAL_STEERING:
        steering_in_progress = false;
        if (err_status == ESP_OK) {
            ESP_LOGI(TAG, "Joined! PAN:0x%04hx Ch:%d Addr:0x%04hx",
                     esp_zb_get_pan_id(), esp_zb_get_current_channel(), esp_zb_get_short_address());
            blink_active = false;
            led_set(0, 0, 50); /* Blue = joined, now binding... */
            find_and_bind_hub();
        } else {
            ESP_LOGW(TAG, "Join failed (status: %s), retry in 3s", esp_err_to_name(err_status));
            blink_active = true;
            hub_connected = false;
            esp_zb_scheduler_alarm((esp_zb_callback_t)retry_steering_alarm,
                                   ESP_ZB_BDB_MODE_NETWORK_STEERING, 3000);
        }
        break;

    case ESP_ZB_ZDO_SIGNAL_LEAVE:
        ESP_LOGW(TAG, "Left network! Will rejoin in 3s...");
        hub_connected = false;
        blink_active = true;
        esp_zb_scheduler_alarm((esp_zb_callback_t)retry_steering_alarm,
                               ESP_ZB_BDB_MODE_NETWORK_STEERING, 3000);
        break;

    case ESP_ZB_COMMON_SIGNAL_CAN_SLEEP:
        break; /* Ignored — we don't sleep */

    default:
        ESP_LOGD(TAG, "Signal: %s (0x%x) status: %s",
                 esp_zb_zdo_signal_to_string(sig_type), sig_type, esp_err_to_name(err_status));
        break;
    }
}

/* ─── Watchdog: detect if hub becomes unreachable ─── */
static void watchdog_task(void *pvParameters)
{
    vTaskDelay(15000 / portTICK_PERIOD_MS); /* Wait for initial connection */
    while (1) {
        vTaskDelay(20000 / portTICK_PERIOD_MS);
        if (!hub_connected && !steering_in_progress) {
            ESP_LOGW(TAG, "Watchdog: not connected, triggering rejoin");
            blink_active = true;
            esp_zb_lock_acquire(portMAX_DELAY);
            esp_zb_scheduler_alarm((esp_zb_callback_t)retry_steering_alarm,
                                   ESP_ZB_BDB_MODE_NETWORK_STEERING, 100);
            esp_zb_lock_release();
        }
    }
}

/* ─── Zigbee task ─── */
static void esp_zb_task(void *pvParameters)
{
    esp_zb_cfg_t cfg = {
        .esp_zb_role = ESP_ZB_DEVICE_TYPE_ED,
        .install_code_policy = INSTALLCODE_POLICY,
        .nwk_cfg.zed_cfg = {
            .ed_timeout = ESP_ZB_ED_AGING_TIMEOUT_64MIN,
            .keep_alive = KEEPALIVE_MS,
        },
    };
    esp_zb_init(&cfg);

    esp_zb_on_off_switch_cfg_t sw_cfg = ESP_ZB_DEFAULT_ON_OFF_SWITCH_CONFIG();
    esp_zb_ep_list_t *ep = esp_zb_on_off_switch_ep_create(HA_SWITCH_EP, &sw_cfg);
    zcl_basic_manufacturer_info_t info = {
        .manufacturer_name = ESP_MANUFACTURER_NAME,
        .model_identifier = ESP_MODEL_IDENTIFIER,
    };
    esp_zcl_utility_add_ep_basic_manufacturer_info(ep, HA_SWITCH_EP, &info);
    esp_zb_device_register(ep);
    esp_zb_set_primary_network_channel_set(ZB_CHANNEL_MASK);
    ESP_ERROR_CHECK(esp_zb_start(false));
    esp_zb_stack_main_loop();
}

void app_main(void)
{
    /* Init LED — white = booting */
    led_strip_config_t strip_cfg = { .strip_gpio_num = RGB_LED_GPIO, .max_leds = 1 };
    led_strip_rmt_config_t rmt_cfg = { .resolution_hz = 10 * 1000 * 1000 };
    led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &led_handle);
    led_set(50, 50, 50);

    esp_zb_platform_config_t config = {
        .radio_config = { .radio_mode = ZB_RADIO_MODE_NATIVE },
        .host_config = { .host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE },
    };
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_zb_platform_config(&config));

    xTaskCreate(blink_task, "blink", 2048, NULL, 3, NULL);
    xTaskCreate(watchdog_task, "watchdog", 3072, NULL, 4, NULL);
    xTaskCreate(esp_zb_task, "Zigbee_main", 4096, NULL, 5, NULL);
}
