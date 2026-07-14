#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_zigbee.h"
#include "ezbee/zha.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))

#define PUMP_RELAY_ENDPOINT  10
#define LIGHT_RELAY_ENDPOINT 11

#define XIAO_D0_GPIO GPIO_NUM_0
#define XIAO_D1_GPIO GPIO_NUM_1

#define RF_SWITCH_POWER_GPIO GPIO_NUM_3
#define RF_SWITCH_SELECT_GPIO GPIO_NUM_14

#define ZIGBEE_STORAGE_PARTITION "zb_storage"
#define ZIGBEE_CHANNEL_MASK       0x07FFF800UL
#define COMMISSIONING_RETRY_US    (1000ULL * 1000ULL)

static const char *TAG = "relay_controller";
static const char manufacturer_name[] = "\x0c" "RelayControl";
static const char model_identifier[] = "\x0b" "XIAO-2RELAY";

typedef struct {
    gpio_num_t gpio;
    uint8_t endpoint;
    const char *name;
} relay_t;

static const relay_t relays[] = {
    {.gpio = XIAO_D0_GPIO, .endpoint = PUMP_RELAY_ENDPOINT, .name = "pump"},
    {.gpio = XIAO_D1_GPIO, .endpoint = LIGHT_RELAY_ENDPOINT, .name = "light"},
};

static esp_timer_handle_t commissioning_retry_timer;
static ezb_bdb_comm_mode_mask_t commissioning_retry_mode;

static const relay_t *relay_for_endpoint(uint8_t endpoint)
{
    for (size_t i = 0; i < ARRAY_SIZE(relays); ++i) {
        if (relays[i].endpoint == endpoint) {
            return &relays[i];
        }
    }
    return NULL;
}

static void relay_set(const relay_t *relay, bool on)
{
    ESP_ERROR_CHECK(gpio_set_level(relay->gpio, on ? 0 : 1));
    ESP_LOGI(TAG, "%s relay %s", relay->name, on ? "on" : "off");
}

static void relay_gpio_init(void)
{
    const gpio_config_t config = {
        .pin_bit_mask = (1ULL << XIAO_D0_GPIO) | (1ULL << XIAO_D1_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    ESP_ERROR_CHECK(gpio_config(&config));
    for (size_t i = 0; i < ARRAY_SIZE(relays); ++i) {
        relay_set(&relays[i], false);
    }
}

static void external_antenna_init(void)
{
    const gpio_config_t power_config = {
        .pin_bit_mask = 1ULL << RF_SWITCH_POWER_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    const gpio_config_t select_config = {
        .pin_bit_mask = 1ULL << RF_SWITCH_SELECT_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    ESP_ERROR_CHECK(gpio_config(&power_config));
    ESP_ERROR_CHECK(gpio_set_level(RF_SWITCH_POWER_GPIO, 0));
    vTaskDelay(pdMS_TO_TICKS(100));
    ESP_ERROR_CHECK(gpio_config(&select_config));
    ESP_ERROR_CHECK(gpio_set_level(RF_SWITCH_SELECT_GPIO, 1));
    ESP_ERROR_CHECK(gpio_hold_en(RF_SWITCH_POWER_GPIO));
    ESP_ERROR_CHECK(gpio_hold_en(RF_SWITCH_SELECT_GPIO));
}

static void nvs_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    err = nvs_flash_init_partition(ZIGBEE_STORAGE_PARTITION);
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase_partition(ZIGBEE_STORAGE_PARTITION));
        err = nvs_flash_init_partition(ZIGBEE_STORAGE_PARTITION);
    }
    ESP_ERROR_CHECK(err);
}

static void schedule_commissioning_retry(ezb_bdb_comm_mode_mask_t mode)
{
    commissioning_retry_mode = mode;
    if (esp_timer_is_active(commissioning_retry_timer)) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_stop(commissioning_retry_timer));
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_start_once(commissioning_retry_timer, COMMISSIONING_RETRY_US));
}

static void start_commissioning_from_zigbee_task(ezb_bdb_comm_mode_mask_t mode)
{
    const ezb_err_t err = ezb_bdb_start_top_level_commissioning(mode);
    if (err != EZB_ERR_NONE) {
        ESP_LOGW(TAG, "Commissioning start failed (0x%04x), retrying", err);
        schedule_commissioning_retry(mode);
    }
}

static void commissioning_retry_callback(void *arg)
{
    (void)arg;

    if (!esp_zigbee_lock_acquire(portMAX_DELAY)) {
        ESP_LOGW(TAG, "Could not acquire Zigbee lock, retrying");
        schedule_commissioning_retry(commissioning_retry_mode);
        return;
    }

    const ezb_err_t err = ezb_bdb_start_top_level_commissioning(commissioning_retry_mode);
    esp_zigbee_lock_release();
    if (err != EZB_ERR_NONE) {
        ESP_LOGW(TAG, "Commissioning retry failed (0x%04x)", err);
        schedule_commissioning_retry(commissioning_retry_mode);
    }
}

static bool zigbee_signal_handler(const ezb_app_signal_t *signal)
{
    const ezb_app_signal_type_t signal_type = ezb_app_signal_get_type(signal);

    switch (signal_type) {
    case EZB_ZDO_SIGNAL_SKIP_STARTUP:
        ESP_LOGI(TAG, "Initializing Zigbee stack");
        start_commissioning_from_zigbee_task(EZB_BDB_MODE_INITIALIZATION);
        break;

    case EZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case EZB_BDB_SIGNAL_DEVICE_REBOOT: {
        const ezb_bdb_comm_status_t status = *(const ezb_bdb_comm_status_t *)ezb_app_signal_get_params(signal);
        if (status != EZB_BDB_STATUS_SUCCESS) {
            ESP_LOGW(TAG, "%s failed (0x%02x), retrying", ezb_app_signal_to_string(signal_type), status);
            schedule_commissioning_retry(EZB_BDB_MODE_INITIALIZATION);
        } else if (ezb_bdb_is_factory_new()) {
            ESP_LOGI(TAG, "Starting network steering");
            start_commissioning_from_zigbee_task(EZB_BDB_MODE_NETWORK_STEERING);
        } else {
            ESP_LOGI(TAG, "Restored Zigbee network state");
        }
        break;
    }

    case EZB_BDB_SIGNAL_STEERING: {
        const ezb_bdb_comm_status_t status = *(const ezb_bdb_comm_status_t *)ezb_app_signal_get_params(signal);
        if (status == EZB_BDB_STATUS_SUCCESS) {
            ezb_extpanid_t extended_pan_id;
            ezb_nwk_get_extended_panid(&extended_pan_id);
            ESP_LOGI(TAG,
                     "Joined network: PAN 0x%04x, extended PAN 0x%016" PRIx64 ", channel %u, address 0x%04x",
                     ezb_nwk_get_panid(), extended_pan_id.u64, ezb_nwk_get_current_channel(),
                     ezb_nwk_get_short_address());
        } else {
            ESP_LOGW(TAG, "Network steering failed (0x%02x), retrying", status);
            schedule_commissioning_retry(EZB_BDB_MODE_NETWORK_STEERING);
        }
        break;
    }

    default:
        ESP_LOGD(TAG, "Zigbee signal %s (0x%02x)", ezb_app_signal_to_string(signal_type), signal_type);
        break;
    }

    return true;
}

static void set_attribute_handler(ezb_zcl_set_attr_value_message_t *message)
{
    if (message == NULL || message->info.status != EZB_ZCL_STATUS_SUCCESS) {
        ESP_LOGW(TAG, "Rejected invalid Zigbee attribute update");
        return;
    }

    if (message->info.cluster_id != EZB_ZCL_CLUSTER_ID_ON_OFF ||
        message->info.cluster_role != EZB_ZCL_CLUSTER_SERVER ||
        message->in.attribute.id != EZB_ZCL_ATTR_ON_OFF_ON_OFF_ID) {
        return;
    }

    if (message->in.attribute.data.type != EZB_ZCL_ATTR_TYPE_BOOL ||
        message->in.attribute.data.size != sizeof(bool) ||
        message->in.attribute.data.value == NULL) {
        message->out.result = EZB_ZCL_STATUS_INVALID_TYPE;
        ESP_LOGW(TAG, "Rejected malformed On/Off attribute");
        return;
    }

    const relay_t *relay = relay_for_endpoint(message->info.dst_ep);
    if (relay == NULL) {
        message->out.result = EZB_ZCL_STATUS_UNSUPPORTED_CLUSTER;
        ESP_LOGW(TAG, "No relay for endpoint %u", message->info.dst_ep);
        return;
    }

    relay_set(relay, *(const bool *)message->in.attribute.data.value);
    message->out.result = EZB_ZCL_STATUS_SUCCESS;
}

static void zigbee_action_handler(ezb_zcl_core_action_callback_id_t callback_id, void *message)
{
    if (callback_id == EZB_ZCL_CORE_SET_ATTR_VALUE_CB_ID) {
        set_attribute_handler(message);
    }
}

static void add_relay_endpoint(ezb_af_device_desc_t device, const relay_t *relay)
{
    const ezb_zha_mains_power_outlet_config_t outlet_config = EZB_ZHA_MAINS_POWER_OUTLET_CONFIG();
    const ezb_af_ep_desc_t endpoint = ezb_zha_create_mains_power_outlet(relay->endpoint, &outlet_config);
    ESP_ERROR_CHECK(endpoint == EZB_INVALID_AF_EP_DESC ? ESP_ERR_NO_MEM : ESP_OK);

    const ezb_zcl_cluster_desc_t basic =
        ezb_af_endpoint_get_cluster_desc(endpoint, EZB_ZCL_CLUSTER_ID_BASIC, EZB_ZCL_CLUSTER_SERVER);
    ESP_ERROR_CHECK(basic == EZB_INVALID_ZCL_CLUSTER_DESC ? ESP_ERR_NOT_FOUND : ESP_OK);
    ESP_ERROR_CHECK(ezb_zcl_basic_cluster_desc_add_attr(
        basic, EZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID, (void *)manufacturer_name));
    ESP_ERROR_CHECK(ezb_zcl_basic_cluster_desc_add_attr(
        basic, EZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID, (void *)model_identifier));
    ESP_ERROR_CHECK(ezb_af_device_add_endpoint_desc(device, endpoint));
}

static void zigbee_task(void *arg)
{
    (void)arg;

    const esp_zigbee_config_t config = {
        .device_config = {
            .device_type = EZB_NWK_DEVICE_TYPE_ROUTER,
            .install_code_policy = false,
            .zczr_config = {
                .max_children = 10,
            },
        },
        .platform_config = {
            .storage_partition_name = ZIGBEE_STORAGE_PARTITION,
            .radio_config = {
                .radio_mode = ESP_ZIGBEE_RADIO_MODE_NATIVE,
            },
        },
    };
    ESP_ERROR_CHECK(esp_zigbee_init(&config));
    ESP_ERROR_CHECK(ezb_bdb_set_primary_channel_set(ZIGBEE_CHANNEL_MASK));
    ezb_aps_secur_enable_distributed_security(false);
    ESP_ERROR_CHECK(ezb_app_signal_add_handler(zigbee_signal_handler));

    const ezb_af_device_desc_t device = ezb_af_create_device_desc();
    ESP_ERROR_CHECK(device == EZB_INVALID_AF_DEVICE_DESC ? ESP_ERR_NO_MEM : ESP_OK);
    for (size_t i = 0; i < ARRAY_SIZE(relays); ++i) {
        add_relay_endpoint(device, &relays[i]);
    }
    ESP_ERROR_CHECK(ezb_af_device_desc_register(device));
    ezb_zcl_core_action_handler_register(zigbee_action_handler);

    ESP_ERROR_CHECK(esp_zigbee_start(false));
    ESP_ERROR_CHECK(esp_zigbee_launch_mainloop());
    ESP_ERROR_CHECK(esp_zigbee_deinit());
    vTaskDelete(NULL);
}

void app_main(void)
{
    relay_gpio_init();
    external_antenna_init();
    nvs_init();

    const esp_timer_create_args_t timer_args = {
        .callback = commissioning_retry_callback,
        .name = "zigbee_retry",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &commissioning_retry_timer));

    const BaseType_t task_created = xTaskCreate(zigbee_task, "zigbee_main", 6144, NULL, 5, NULL);
    ESP_ERROR_CHECK(task_created == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}
