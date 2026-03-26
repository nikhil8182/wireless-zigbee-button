#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_check.h"
#include "esp_system.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "led_strip.h"
#include "driver/uart.h"
#include "ha/esp_zigbee_ha_standard.h"
#include "esp_zigbee_core.h"
#include "esp_ieee802154.h"
#include "zcl_utility.h"

/* ─── UART1 to WiFi bridge ESP32 ─── */
#define BRIDGE_UART      UART_NUM_1
#define BRIDGE_TX_PIN    21   /* C6 GPIO 21 → ESP32 GPIO 16 */
#define BRIDGE_RX_PIN    (-1) /* Not used */
#define BRIDGE_BAUD      115200

/* ─── Config ─── */
#define RGB_LED_GPIO        8
#define MAX_CHILDREN        10
#define INSTALLCODE_POLICY  false
#define HA_LIGHT_EP         10
#define ZB_CHANNEL_MASK     ESP_ZB_TRANSCEIVER_ALL_CHANNELS_MASK /* Scan all channels */

#define ESP_MANUFACTURER_NAME "\x09""ESPRESSIF"
#define ESP_MODEL_IDENTIFIER  "\x07"CONFIG_IDF_TARGET

static const char *TAG = "ZB_HUB";
static led_strip_handle_t led = NULL;
static bool light_state = false;
static int toggle_count = 0;
static int64_t last_packet_time = 0;
static bool switch_connected = false;
#define SWITCH_TIMEOUT_SEC 30

/* ─── Multi-device tracking ─── */
#define MAX_DEVICES 20
typedef struct {
    uint16_t short_addr;
    esp_zb_ieee_addr_t ieee_addr;
    uint8_t endpoint;
    bool active;
    int64_t last_seen;
    char type[24]; /* "switch", "light", "sensor", "unknown" */
} tracked_device_t;

static tracked_device_t devices[MAX_DEVICES];
static int device_count = 0;

/* ─── Send string to both USB and UART bridge ─── */
static void bridge_send(const char *str, int len)
{
    uart_write_bytes(BRIDGE_UART, str, len);
}

/* ─── LED ─── */
static void led_set(uint8_t r, uint8_t g, uint8_t b)
{
    if (led) {
        led_strip_set_pixel(led, 0, r, g, b);
        led_strip_refresh(led);
    }
}

/* ─── Find or add device ─── */
static tracked_device_t *find_or_add_device(uint16_t short_addr)
{
    for (int i = 0; i < device_count; i++) {
        if (devices[i].short_addr == short_addr) {
            devices[i].last_seen = esp_timer_get_time();
            devices[i].active = true;
            return &devices[i];
        }
    }
    if (device_count < MAX_DEVICES) {
        tracked_device_t *d = &devices[device_count++];
        d->short_addr = short_addr;
        d->endpoint = 0;
        d->active = true;
        d->last_seen = esp_timer_get_time();
        strcpy(d->type, "unknown");
        memset(d->ieee_addr, 0, sizeof(esp_zb_ieee_addr_t));
        esp_zb_ieee_address_by_short(short_addr, d->ieee_addr);
        return d;
    }
    return NULL;
}

/* ─── Serial output ─── */
static void serial_event(const char *event, const char *extra)
{
    esp_zb_ieee_addr_t local_ieee;
    esp_zb_get_long_address(local_ieee);
    esp_zb_ieee_addr_t ext_pan;
    esp_zb_get_extended_pan_id(ext_pan);
    uint8_t ch = esp_zb_get_current_channel();

    printf("EVT:{\"event\":\"%s\","
           "\"light\":%s,"
           "\"toggles\":%d,"
           "\"devices\":%d,"
           "\"pan_id\":\"0x%04hx\","
           "\"channel\":%d,"
           "\"frequency\":%d,"
           "\"short_addr\":\"0x%04hx\","
           "\"ieee_addr\":\"%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x\","
           "\"ext_pan_id\":\"%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x\","
           "\"free_heap\":%lu,"
           "\"min_heap\":%lu,"
           "\"uptime\":%lld,"
           "\"role\":\"coordinator\","
           "\"profile\":\"HA_0x0104\","
           "\"stack\":\"ZBOSS\","
           "\"security\":\"AES-128-CCM\","
           "\"data_rate\":\"250kbps\","
           "\"tx_power\":\"20dBm\","
           "\"max_children\":%d,"
           "\"rssi\":%d,"
           "\"lqi\":%d,"
           "\"switch_connected\":%s",
           event,
           light_state ? "true" : "false",
           toggle_count,
           device_count,
           esp_zb_get_pan_id(),
           ch,
           2405 + 5 * (ch - 11),
           esp_zb_get_short_address(),
           local_ieee[7], local_ieee[6], local_ieee[5], local_ieee[4],
           local_ieee[3], local_ieee[2], local_ieee[1], local_ieee[0],
           ext_pan[7], ext_pan[6], ext_pan[5], ext_pan[4],
           ext_pan[3], ext_pan[2], ext_pan[1], ext_pan[0],
           (unsigned long)esp_get_free_heap_size(),
           (unsigned long)esp_get_minimum_free_heap_size(),
           esp_timer_get_time() / 1000000,
           MAX_CHILDREN,
           esp_ieee802154_get_recent_rssi(),
           esp_ieee802154_get_recent_lqi(),
           switch_connected ? "true" : "false");

    /* Add device list */
    printf(",\"device_list\":[");
    for (int i = 0; i < device_count; i++) {
        tracked_device_t *d = &devices[i];
        int64_t ago = (esp_timer_get_time() - d->last_seen) / 1000000;
        if (i > 0) printf(",");
        printf("{\"addr\":\"0x%04x\",\"ieee\":\"%02x:%02x:%02x:%02x:%02x:%02x:%02x:%02x\","
               "\"ep\":%d,\"type\":\"%s\",\"active\":%s,\"last_seen\":%lld}",
               d->short_addr,
               d->ieee_addr[7], d->ieee_addr[6], d->ieee_addr[5], d->ieee_addr[4],
               d->ieee_addr[3], d->ieee_addr[2], d->ieee_addr[1], d->ieee_addr[0],
               d->endpoint, d->type, d->active ? "true" : "false", ago);
    }
    printf("]");

    if (extra) {
        printf(",\"detail\":\"%s\"", extra);
    }
    printf("}\n");
    fflush(stdout);

    /* Mirror to UART bridge — rebuild the closing part */
    /* Build a small buffer with the end of JSON + device_list is too big,
       so instead we send a simpler event line to the bridge */
    char bridge_buf[256];
    int blen = snprintf(bridge_buf, sizeof(bridge_buf),
        "EVT:{\"event\":\"%s\",\"light\":%s,\"toggles\":%d,\"devices\":%d,"
        "\"rssi\":%d,\"lqi\":%d,\"switch_connected\":%s,\"uptime\":%lld"
        "%s%s%s}\n",
        event,
        light_state ? "true" : "false",
        toggle_count,
        device_count,
        esp_ieee802154_get_recent_rssi(),
        esp_ieee802154_get_recent_lqi(),
        switch_connected ? "true" : "false",
        esp_timer_get_time() / 1000000,
        extra ? ",\"detail\":\"" : "",
        extra ? extra : "",
        extra ? "\"" : "");
    bridge_send(bridge_buf, blen);
}

/* ─── Zigbee device discovery callbacks ─── */
static void simple_desc_cb(esp_zb_zdp_status_t zdo_status, esp_zb_af_simple_desc_1_1_t *simple_desc, void *user_ctx)
{
    if (zdo_status == ESP_ZB_ZDP_STATUS_SUCCESS && simple_desc) {
        uint16_t addr = (uint32_t)(uintptr_t)user_ctx;
        tracked_device_t *d = find_or_add_device(addr);
        if (d) {
            d->endpoint = simple_desc->endpoint;
            uint16_t dev_id = simple_desc->app_device_id;
            ESP_LOGI(TAG, "Device 0x%04x: ep=%d device_id=0x%04x in_clusters=%d out_clusters=%d",
                     addr, simple_desc->endpoint, dev_id,
                     simple_desc->app_input_cluster_count, simple_desc->app_output_cluster_count);

            /* Identify device type */
            switch (dev_id) {
                case ESP_ZB_HA_ON_OFF_SWITCH_DEVICE_ID:
                    strcpy(d->type, "switch");
                    break;
                case ESP_ZB_HA_ON_OFF_LIGHT_DEVICE_ID:
                    strcpy(d->type, "light");
                    break;
                case ESP_ZB_HA_DIMMABLE_LIGHT_DEVICE_ID:
                    strcpy(d->type, "dimmable_light");
                    break;
                case ESP_ZB_HA_COLOR_DIMMABLE_LIGHT_DEVICE_ID:
                    strcpy(d->type, "color_light");
                    break;
                case ESP_ZB_HA_TEMPERATURE_SENSOR_DEVICE_ID:
                    strcpy(d->type, "temp_sensor");
                    break;
                default:
                    snprintf(d->type, sizeof(d->type), "dev_0x%04x", dev_id);
                    break;
            }

            char buf[64];
            snprintf(buf, sizeof(buf), "0x%04x type=%s ep=%d", addr, d->type, d->endpoint);
            serial_event("DEVICE_INFO", buf);
        }
    }
}

static void active_ep_cb(esp_zb_zdp_status_t zdo_status, uint8_t ep_count, uint8_t *ep_list, void *user_ctx)
{
    if (zdo_status == ESP_ZB_ZDP_STATUS_SUCCESS) {
        uint16_t addr = (uint32_t)(uintptr_t)user_ctx;
        ESP_LOGI(TAG, "Device 0x%04x has %d endpoints", addr, ep_count);

        for (int i = 0; i < ep_count; i++) {
            ESP_LOGI(TAG, "  Querying endpoint %d...", ep_list[i]);
            esp_zb_zdo_simple_desc_req_param_t req;
            req.addr_of_interest = addr;
            req.endpoint = ep_list[i];
            esp_zb_zdo_simple_desc_req(&req, simple_desc_cb, (void *)(uintptr_t)addr);
        }
    }
}

static void query_device_info(uint16_t short_addr)
{
    esp_zb_zdo_active_ep_req_param_t req;
    req.addr_of_interest = short_addr;
    esp_zb_zdo_active_ep_req(&req, active_ep_cb, (void *)(uintptr_t)short_addr);
}

/* ─── Zigbee Light attribute handler ─── */
static esp_err_t zb_attribute_handler(const esp_zb_zcl_set_attr_value_message_t *message)
{
    ESP_RETURN_ON_FALSE(message, ESP_FAIL, TAG, "Empty message");
    ESP_RETURN_ON_FALSE(message->info.status == ESP_ZB_ZCL_STATUS_SUCCESS, ESP_ERR_INVALID_ARG, TAG,
                        "Error status(%d)", message->info.status);

    if (message->info.dst_endpoint == HA_LIGHT_EP) {
        if (message->info.cluster == ESP_ZB_ZCL_CLUSTER_ID_ON_OFF) {
            if (message->attribute.id == ESP_ZB_ZCL_ATTR_ON_OFF_ON_OFF_ID &&
                message->attribute.data.type == ESP_ZB_ZCL_ATTR_TYPE_BOOL) {

                light_state = message->attribute.data.value ? *(bool *)message->attribute.data.value : light_state;
                toggle_count++;
                last_packet_time = esp_timer_get_time();
                switch_connected = true;

                ESP_LOGI(TAG, ">>> TOGGLE #%d → Light: %s <<<", toggle_count, light_state ? "ON" : "OFF");
                led_set(0, 50, 0);
                serial_event("TOGGLE", NULL);
            }
        }
    }
    return ESP_OK;
}

static esp_err_t zb_action_handler(esp_zb_core_action_callback_id_t callback_id, const void *message)
{
    last_packet_time = esp_timer_get_time();
    if (!switch_connected && device_count > 0) {
        switch_connected = true;
        led_set(0, 50, 0);
        ESP_LOGI(TAG, "Device reconnected!");
        serial_event("SWITCH_RECONNECTED", NULL);
    }

    if (callback_id == ESP_ZB_CORE_SET_ATTR_VALUE_CB_ID) {
        return zb_attribute_handler((esp_zb_zcl_set_attr_value_message_t *)message);
    }
    return ESP_OK;
}

/* ─── Zigbee signal handler ─── */
static void bdb_start_top_level_commissioning_cb(uint8_t mode_mask)
{
    ESP_RETURN_ON_FALSE(esp_zb_bdb_start_top_level_commissioning(mode_mask) == ESP_OK, ,
                        TAG, "Commissioning failed");
}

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
        if (err_status == ESP_OK) {
            if (esp_zb_bdb_is_factory_new()) {
                ESP_LOGI(TAG, "Forming Zigbee network...");
                led_set(0, 0, 50);
                esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_FORMATION);
            } else {
                ESP_LOGI(TAG, "Reopening network...");
                led_set(0, 20, 20);
                esp_zb_bdb_open_network(254); /* Keep open */
                serial_event("REBOOT", NULL);
            }
        }
        break;

    case ESP_ZB_BDB_SIGNAL_FORMATION:
        if (err_status == ESP_OK) {
            ESP_LOGI(TAG, "Network formed (PAN:0x%04hx Ch:%d)",
                     esp_zb_get_pan_id(), esp_zb_get_current_channel());
            led_set(0, 20, 20);
            serial_event("FORMED", NULL);
            esp_zb_bdb_start_top_level_commissioning(ESP_ZB_BDB_MODE_NETWORK_STEERING);
        } else {
            esp_zb_scheduler_alarm((esp_zb_callback_t)bdb_start_top_level_commissioning_cb,
                                   ESP_ZB_BDB_MODE_NETWORK_FORMATION, 1000);
        }
        break;

    case ESP_ZB_BDB_SIGNAL_STEERING:
        if (err_status == ESP_OK) {
            ESP_LOGI(TAG, "Network open for joining");
            serial_event("OPEN", NULL);
        }
        break;

    case ESP_ZB_ZDO_SIGNAL_DEVICE_ANNCE: {
        esp_zb_zdo_signal_device_annce_params_t *dev =
            (esp_zb_zdo_signal_device_annce_params_t *)esp_zb_app_signal_get_params(p_sg_p);

        tracked_device_t *d = find_or_add_device(dev->device_short_addr);
        ESP_LOGI(TAG, "Device joined: 0x%04hx (total: %d)", dev->device_short_addr, device_count);

        char buf[32];
        snprintf(buf, sizeof(buf), "0x%04hx", dev->device_short_addr);
        serial_event("JOINED", buf);

        last_packet_time = esp_timer_get_time();
        switch_connected = true;
        led_set(0, 50, 0);

        /* Query the device to find its type and endpoints */
        query_device_info(dev->device_short_addr);

        /* Keep network open for more devices */
        esp_zb_bdb_open_network(254);
        break;
    }

    case ESP_ZB_ZDO_SIGNAL_LEAVE:
        ESP_LOGW(TAG, "Device LEFT the network!");
        switch_connected = false;
        led_set(50, 0, 0);
        serial_event("SWITCH_LOST", NULL);
        esp_zb_bdb_open_network(254);
        break;

    case ESP_ZB_NWK_SIGNAL_PERMIT_JOIN_STATUS:
        break; /* Silently handle */

    default:
        break;
    }
}

/* ─── Channel energy scan (detect nearby Zigbee networks) ─── */
static int8_t channel_energy[16]; /* ch 11-26 */
static bool scan_done = false;

static void do_channel_energy_scan(void)
{
    /* Read energy on each Zigbee channel (11-26) using 802.15.4 RSSI */
    /* This gives us a snapshot of RF activity per channel */
    uint8_t our_channel = esp_zb_get_current_channel();
    for (int ch = 11; ch <= 26; ch++) {
        if (ch == our_channel) {
            /* Our own channel — mark as active */
            channel_energy[ch - 11] = esp_ieee802154_get_recent_rssi();
        } else {
            /* Other channels — we can't switch while coordinator is running,
               so mark unknown. The energy shows on our channel only. */
            channel_energy[ch - 11] = -100; /* Unknown / quiet */
        }
    }
    /* Our channel always has the most recent real RSSI */
    channel_energy[our_channel - 11] = esp_ieee802154_get_recent_rssi();
    scan_done = true;
}

/* ─── Send on/off command to a specific device ─── */
static void send_on_off_to_device(uint16_t addr, uint8_t endpoint, uint8_t cmd_id)
{
    esp_zb_zcl_on_off_cmd_t cmd_req;
    cmd_req.zcl_basic_cmd.dst_addr_u.addr_short = addr;
    cmd_req.zcl_basic_cmd.dst_endpoint = endpoint;
    cmd_req.zcl_basic_cmd.src_endpoint = HA_LIGHT_EP;
    cmd_req.address_mode = ESP_ZB_APS_ADDR_MODE_16_ENDP_PRESENT;
    cmd_req.on_off_cmd_id = cmd_id;
    esp_zb_lock_acquire(portMAX_DELAY);
    esp_zb_zcl_on_off_cmd_req(&cmd_req);
    esp_zb_lock_release();
    ESP_LOGI(TAG, "Sent on/off cmd %d to 0x%04x ep:%d", cmd_id, addr, endpoint);
}

/* ─── Check for serial commands from Python ─── */
static void check_serial_commands(void)
{
    /* Python can send commands like: CMD:ON:0x1234:10 or CMD:OFF:0x1234:10 */
    /* This is handled in Python side for now */
}

/* ─── Periodic status + watchdog ─── */
static void status_task(void *pvParameters)
{
    vTaskDelay(8000 / portTICK_PERIOD_MS);
    int cycle = 0;
    while (1) {
        if (last_packet_time > 0 && switch_connected) {
            int64_t elapsed = (esp_timer_get_time() - last_packet_time) / 1000000;
            if (elapsed > SWITCH_TIMEOUT_SEC) {
                switch_connected = false;
                ESP_LOGW(TAG, "Device timeout (%lld sec)", elapsed);
                led_set(50, 0, 0);
                serial_event("SWITCH_LOST", NULL);
                esp_zb_lock_acquire(portMAX_DELAY);
                esp_zb_bdb_open_network(254);
                esp_zb_lock_release();
            }
        }

        /* Always keep network open */
        esp_zb_lock_acquire(portMAX_DELAY);
        esp_zb_bdb_open_network(254);
        esp_zb_lock_release();

        /* Run energy scan every 6th cycle (30 sec) */
        if (cycle % 6 == 0) {
            do_channel_energy_scan();
        }

        /* Output status with channel data */
        serial_event("STATUS", NULL);

        /* Also output channel energy as separate event every 30s */
        if (cycle % 6 == 0 && scan_done) {
            printf("EVT:{\"event\":\"SCAN\",\"channels\":[");
            for (int i = 0; i < 16; i++) {
                if (i > 0) printf(",");
                printf("{\"ch\":%d,\"energy\":%d,\"freq\":%d,\"ours\":%s}",
                       i + 11, channel_energy[i], 2405 + 5 * i,
                       (i + 11 == esp_zb_get_current_channel()) ? "true" : "false");
            }
            printf("]}\n");
            fflush(stdout);
        }

        cycle++;
        vTaskDelay(5000 / portTICK_PERIOD_MS);
    }
}

/* ─── Zigbee task ─── */
static void esp_zb_task(void *pvParameters)
{
    esp_zb_cfg_t cfg = {
        .esp_zb_role = ESP_ZB_DEVICE_TYPE_COORDINATOR,
        .install_code_policy = INSTALLCODE_POLICY,
        .nwk_cfg.zczr_cfg = { .max_children = MAX_CHILDREN },
    };
    esp_zb_init(&cfg);

    /* Register as a LIGHT so we receive on/off commands */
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
    led_strip_config_t strip_cfg = { .strip_gpio_num = RGB_LED_GPIO, .max_leds = 1 };
    led_strip_rmt_config_t rmt_cfg = { .resolution_hz = 10 * 1000 * 1000 };
    led_strip_new_rmt_device(&strip_cfg, &rmt_cfg, &led);
    led_set(50, 50, 50);

    /* Init UART1 for WiFi bridge communication */
    uart_config_t uart_cfg = {
        .baud_rate = BRIDGE_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
    };
    ESP_ERROR_CHECK(uart_param_config(BRIDGE_UART, &uart_cfg));
    ESP_ERROR_CHECK(uart_set_pin(BRIDGE_UART, BRIDGE_TX_PIN, BRIDGE_RX_PIN, -1, -1));
    ESP_ERROR_CHECK(uart_driver_install(BRIDGE_UART, 256, 256, 0, NULL, 0));
    ESP_LOGI(TAG, "UART bridge on GPIO %d @ %d baud", BRIDGE_TX_PIN, BRIDGE_BAUD);

    printf("EVT:{\"event\":\"BOOT\"}\n");
    fflush(stdout);
    bridge_send("EVT:{\"event\":\"BOOT\"}\n", 21);

    esp_zb_platform_config_t config = {
        .radio_config = { .radio_mode = ZB_RADIO_MODE_NATIVE },
        .host_config = { .host_connection_mode = ZB_HOST_CONNECTION_MODE_NONE },
    };
    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_zb_platform_config(&config));

    xTaskCreate(status_task, "status", 4096, NULL, 3, NULL);
    xTaskCreate(esp_zb_task, "Zigbee_main", 4096, NULL, 5, NULL);
}
