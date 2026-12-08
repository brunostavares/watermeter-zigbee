#include <stdlib.h>

#include "esp_check.h"
#include "esp_err.h"
#include "esp_log.h"

#ifdef CONFIG_PM_ENABLE
#include "esp_pm.h"
#include "esp_sleep.h"
#endif

#if CONFIG_ESP_SLEEP_DEBUG
#include "esp_private/esp_pmu.h"
#include "esp_private/esp_sleep_internal.h"
#endif

#if SOC_RTCIO_INPUT_OUTPUT_SUPPORTED
#include "driver/rtc_io.h"
#endif

#include "esp_rom_sys.h"

#include "alarm_timer.h"

#include "esp_zigbee.h"

#include "watermeter.h"

#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_adc/adc_oneshot.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_timer.h"
#include "ezbee/bdb.h"
#include "ezbee/app_signals.h"
#include "ezbee/nwk.h"
#include "ezbee/zcl/zcl_common.h"
#include "ezbee/zcl/cluster/basic.h"
#include "ezbee/zcl/cluster/identify.h"
#include "ezbee/zcl/cluster/metering.h"
#include "ezbee/af.h"
#include "ezbee/zha.h"

#include "led_strip.h"
#define RGB_LED_GPIO        GPIO_NUM_8
static led_strip_handle_t led_strip = NULL;

// ============================================================ //
// CONFIGURAÇÕES E PINOS
// ============================================================ //
#define HA_ENDPOINT             1
#define ESP_MANUFACTURER_NAME   "TavaresLAB"
#define ESP_MODEL_IDENTIFIER    "WaterMeter"

#define CNY70_LED_GPIO          GPIO_NUM_1
#define ADC_UNIT_USED           ADC_UNIT_1
#define CNY70_ADC_CHANNEL       ADC_CHANNEL_0  // GPIO0
#define BATTERY_ADC_CHANNEL     ADC_CHANNEL_2  // GPIO2

// Limites do CNY70 (Histerese)
#define ADC_TRUE_LIMIT          300
#define ADC_FALSE_LIMIT         1000

// Intervalo de amostragem (10 segundos) e estabilização do LED IR
#define LEITURA_INTERVALO_MS    10000
#define LED_ESTABILIZACAO_US    500
#define INTERVALO_HEATBEAT      360 // O adc task roda a cada 10 segundos, o dispositivo vai enviar dados repedidos depois de 3600 seg
#define INTERVALO_RECONNECT     780 // Quantidades de ticks do ADC (10 seg) sem receber ZCL Response para reiniciar ESP ***780 = 2h10min (no mínimo perdeu 2 heatbeats)
// Incremento por volta detectada (10 Litros)
#define INCREMENTO_LITROS       10

#define NVS_NAMESPACE           "water_meter"
#define NVS_KEY_VOLTAS          "total_voltas"

#define BOOT_BUTTON_GPIO    GPIO_NUM_9 
#define RESET_HOLD_TIME_MS  3000 // Tempo necessário segurando o botão boot para reset (3 segundos)

#define BATTERY_100_PERCENT     1900
#define BATTERY_0_PERCENT       1500

#define RF_SWITCH_ENABLE_GPIO   GPIO_NUM_3
#define RF_ANT_SELECT_GPIO      GPIO_NUM_14

static adc_oneshot_unit_handle_t adc_handle;

// ============================================================ //
// VARIÁVEIS DE ESTADO E MEDIÇÃO
// ============================================================ //
static volatile int adc_raw = 0;
static volatile bool cny_estado = false;
static volatile uint64_t total_voltas = 0; // Total acumulado em Litros
static volatile bool estado_inicializado = false;
static volatile bool zigbee_connected = false;
static volatile uint16_t heatbeat_counter = 0;
static volatile uint8_t battery_percentage = 100;
static volatile uint16_t reconnect = 0;

portMUX_TYPE meter_mux = portMUX_INITIALIZER_UNLOCKED;

// Protótipo
static void report_zigbee_measurement(uint64_t current_volume);

static const char *TAG = "LIGHT_SLEEP_END_DEVICE";

// HoursInOperation (atributo 0x0202 do Metering)
static uint32_t seconds_in_operation = 0;   // usamos uint32_t por praticidade
static volatile uint32_t hours_in_operation = 0;   // usamos uint32_t por praticidade


// configura antena exterma
static void rf_antenna_external_init(void)
{
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << RF_SWITCH_ENABLE_GPIO) | (1ULL << RF_ANT_SELECT_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));

    gpio_set_level(RF_SWITCH_ENABLE_GPIO, 0);  // habilita a chave de RF
    gpio_set_level(RF_ANT_SELECT_GPIO, 1);     // 1 = antena externa, 0 = interna

    // Mantém os níveis durante o light sleep
    gpio_hold_en(RF_SWITCH_ENABLE_GPIO);
    gpio_hold_en(RF_ANT_SELECT_GPIO);
}


// --------------------------- LED ------------------------------------

static void status_led_init(void)
{
    led_strip_config_t strip_config = {
        .strip_gpio_num = RGB_LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .flags.invert_out = false,
    };

    led_strip_rmt_config_t rmt_config = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000, // 10MHz
        .flags.with_dma = false,
    };

    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip));
    led_strip_clear(led_strip);
}

static void status_led_set_red(void)
{
    if (led_strip) {
        // Define R=32, G=0, B=0 (valor entre 0 e 255; 32 é suficiente para economizar energia)
        led_strip_set_pixel(led_strip, 0, 32, 0, 0); 
        led_strip_refresh(led_strip);
    }
}

static void status_led_off(void)
{
    if (led_strip) {
        led_strip_clear(led_strip);
    }
}

// ============================================================ //
// ALARM TIMER (AGENDADOR DE TAREFFA) usage alarm_timer_schedule(minha_funcao, meu_argumento(uint), 5000 '5 segundos');
// ============================================================ //

typedef struct alarm_timer_s {
    esp_timer_handle_t     timer;
    alarm_timer_callback_t cb;
    alarm_timer_arg_t      arg;
} alarm_timer_t;

static void alarm_timer_cb(void *arg)
{
    alarm_timer_t *alarm = (alarm_timer_t *)arg;

    esp_timer_delete(alarm->timer);
    alarm->cb(alarm->arg);
    free(alarm);
}

esp_err_t alarm_timer_schedule(alarm_timer_callback_t cb, alarm_timer_arg_t arg, uint32_t time_ms)
{
    if (cb == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    alarm_timer_t *alarm = malloc(sizeof(alarm_timer_t));
    if (alarm == NULL) {
        return ESP_ERR_NO_MEM;
    }

    alarm->cb    = cb;
    alarm->arg   = arg;
    alarm->timer = NULL;

    esp_timer_create_args_t timer_args = {
        .callback = alarm_timer_cb,
        .arg      = alarm,
    };

    esp_err_t err = esp_timer_create(&timer_args, &alarm->timer);
    if (err != ESP_OK) {
        free(alarm);
        return err;
    }

    uint64_t time_us = (uint64_t)time_ms * 1000;
    err              = esp_timer_start_once(alarm->timer, time_us);
    if (err != ESP_OK) {
        esp_timer_delete(alarm->timer);
        free(alarm);
        return err;
    }

    return ESP_OK;
}

// ============================================================ //
// Verifica no startup se o botão de boot está pressionado para executar reset
// ============================================================ //

void check_factory_reset_button(void)
{
    // Configura o pino do botão BOOT como entrada com Pull-up interno
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << BOOT_BUTTON_GPIO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);

    int hold_time = 0;
    // O botão BOOT tem lógica invertida (0 = Pressionado, 1 = Solto)
    while (gpio_get_level(BOOT_BUTTON_GPIO) == 0) {
        vTaskDelay(pdMS_TO_TICKS(100));
        hold_time += 100;

        if (hold_time >= RESET_HOLD_TIME_MS) {
            // Apaga APENAS as credenciais e dados de rede Zigbee da NVS
            esp_zigbee_factory_reset();
            // Aguarda um momento para a gravação e reinicia o chip
            vTaskDelay(pdMS_TO_TICKS(1000));
            esp_restart();
        }
    }
}

// ============================================================ //
// GERENCIAMENTO NVS
// ============================================================ //
static void carregar_total_voltas(void)
{
    nvs_handle_t nvs_h;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs_h);
    if (ret == ESP_ERR_NVS_NOT_FOUND) {
        total_voltas = 0;
        ESP_LOGI(TAG, "Nenhum contador salvo na NVS. Iniciando em 0 L.");
        return;
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Erro ao abrir NVS para leitura: %s", esp_err_to_name(ret));
        total_voltas = 0;
        return;
    }

    uint32_t valor_salvo = 0;
    ret = nvs_get_u32(nvs_h, NVS_KEY_VOLTAS, &valor_salvo);
    nvs_close(nvs_h);

    if (ret == ESP_OK) {
        total_voltas = (uint64_t)valor_salvo;
        ESP_LOGI(TAG, "Total de volume carregado da NVS: %llu L", total_voltas);
    } else {
        total_voltas = 0;
        ESP_LOGI(TAG, "Falha na leitura da NVS (%s). Iniciando em 0 L.", esp_err_to_name(ret));
    }
}

static void salvar_total_voltas(void)
{
    nvs_handle_t nvs_h;
    esp_err_t ret = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs_h);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Erro ao abrir NVS para escrita: %s", esp_err_to_name(ret));
        return;
    }

    ret = nvs_set_u32(nvs_h, NVS_KEY_VOLTAS, (uint32_t)total_voltas);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Erro ao gravar total de voltas na NVS: %s", esp_err_to_name(ret));
        nvs_close(nvs_h);
        return;
    }

    ret = nvs_commit(nvs_h);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Erro no commit da NVS: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "Total de volume salvo na NVS: %llu L", total_voltas);
    }
    nvs_close(nvs_h);
}

// ============================================================
// BATTERY PERCENTAGE
// ============================================================

static uint8_t calculate_battery_percentage(int battery_adc)
{

    if (battery_adc > BATTERY_100_PERCENT){
        return 100;
    };

    if (battery_adc < BATTERY_0_PERCENT){
        return 0;
    };

    uint8_t new_percentage = ((battery_adc - BATTERY_0_PERCENT) / 4);
    if (new_percentage < battery_percentage) {
        return new_percentage;
    };

    return battery_percentage;
}

// ============================================================ //
// INICIALIZAÇÃO DE HARDWARE (GPIO & ADC)
// ============================================================ //
static void cny70_led_init(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << CNY70_LED_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    ESP_ERROR_CHECK(gpio_config(&io_conf));
    gpio_set_level(CNY70_LED_GPIO, 1); // HIGH = LED IR Desligado
    ESP_LOGI(TAG, "LED IR (GPIO6) configurado.");
}

static void adc_init(void)
{
    adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = ADC_UNIT_USED
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_config, &adc_handle));

    adc_oneshot_chan_cfg_t config = {
        .bitwidth = ADC_BITWIDTH_DEFAULT,
        .atten = ADC_ATTEN_DB_12
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc_handle, CNY70_ADC_CHANNEL, &config));
    ESP_ERROR_CHECK(adc_oneshot_config_channel(adc_handle, BATTERY_ADC_CHANNEL, &config));
    ESP_LOGI(TAG, "ADC configurado: GPIO4 (CNY70) + GPIO0 (bateria)");
}

// ============================================================ //
// TAREFA DE LEITURA DO SENSOR CNY70 (A CADA 10 SEGUNDOS)
// ============================================================ //
static void adc_task(void *pvParameters)
{
    while (1) {
        int raw = 0;
        seconds_in_operation += 10;
        hours_in_operation = seconds_in_operation / 3600;

    #if CONFIG_ESP_SLEEP_DEBUG
        esp_pm_dump_locks(stdout);
    #endif /* CONFIG_ESP_SLEEP_DEBUG */

        // 1. Liga o LED IR (GPIO4 LOW)
        gpio_set_level(CNY70_LED_GPIO, 0);

        //esp_pm_dump_locks(stdout);

        // 2. Aguarda estabilizar a emissão (20ms)
        esp_rom_delay_us(LED_ESTABILIZACAO_US);
        //vTaskDelay(pdMS_TO_TICKS(LED_ESTABILIZACAO_MS));

        // 3. Efetua a leitura do ADC
        esp_err_t ret = adc_oneshot_read(adc_handle, CNY70_ADC_CHANNEL, &raw);

        // 4. Desliga o LED IR imediatamente (GPIO4 HIGH)
        gpio_set_level(CNY70_LED_GPIO, 1);

        if (ret == ESP_OK) {
            adc_raw = raw;
            bool novo_estado = cny_estado;

            if (raw < ADC_TRUE_LIMIT) {
                novo_estado = true;
            } else if (raw > ADC_FALSE_LIMIT) {
                novo_estado = false;
            }

            if (!estado_inicializado) {
                cny_estado = novo_estado;
                estado_inicializado = true;
                ESP_LOGI(TAG, "Estado inicial CNY: %s | ADC: %d | Total: %llu L",
                         cny_estado ? "TRUE" : "FALSE", adc_raw, total_voltas);
            } else {
                // Transição FALSE -> TRUE indica detecção de volta
                if (cny_estado == false && novo_estado == true) {
                    uint64_t novo_total;

                    portENTER_CRITICAL(&meter_mux);
                    total_voltas += INCREMENTO_LITROS;
                    novo_total = total_voltas;
                    portEXIT_CRITICAL(&meter_mux);

                    ESP_LOGI(TAG, ">>> VOLTA DETECTADA! +%d L | Novo Total: %llu L", INCREMENTO_LITROS, novo_total);

                    salvar_total_voltas();

                    report_zigbee_measurement(novo_total);
                }
                cny_estado = novo_estado;
            }
        } else {
            ESP_LOGE(TAG, "Erro na leitura do ADC: %s", esp_err_to_name(ret));
        }

        heatbeat_counter++;
        if (heatbeat_counter >= INTERVALO_HEATBEAT) {
            ESP_LOGI(TAG, ">>> Enviando Heatbeat...");
            report_zigbee_measurement(total_voltas);
        }

        reconnect++; //zerado no esp_zigbee_zcl_core_action_handler
        if (reconnect >= INTERVALO_RECONNECT) {
            ESP_LOGE(TAG, ">>> REINICIANDO ESP");
            esp_restart();
        }
        vTaskDelay(pdMS_TO_TICKS(LEITURA_INTERVALO_MS));
    }
}

// ============================================================ //
// ENVIO ZIGBEE (CLUSTER METERING / ZIGBEE2MQTT)
// ============================================================ //

static void report_zigbee_measurement(uint64_t current_volume)
{
    if (!zigbee_connected) {
        return;
    }

    ezb_zcl_uint48_t volume_total_u48 = (ezb_zcl_uint48_t)(current_volume & 0xFFFFFFFFFFFFULL);

    // Leitura do ADC Battery
    int battery_raw;
    adc_oneshot_read(adc_handle, BATTERY_ADC_CHANNEL, &battery_raw);
    ESP_LOGI(TAG, "Bateria: %d", battery_raw);

    esp_zigbee_lock_acquire(portMAX_DELAY);

    // CURRENT_SUMMATION_DELIVERED
    ezb_zcl_set_attr_value(
        HA_ENDPOINT,
        EZB_ZCL_CLUSTER_ID_METERING,
        EZB_ZCL_CLUSTER_SERVER,
        EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID,
        0,
        &volume_total_u48,
        false
    );
    // HOURS_IN_OPERATION
    uint32_t value = hours_in_operation;
    ezb_zcl_set_attr_value(
        HA_ENDPOINT,
        EZB_ZCL_CLUSTER_ID_METERING,
        EZB_ZCL_CLUSTER_SERVER,
        EZB_ZCL_ATTR_METERING_HOURS_IN_OPERATION_ID,
        0,              // manufacturer code
        &value,
        false
    );

    // BATTERY_VOLTAGE
    uint8_t bat_voltage = (uint8_t)((battery_raw * 2) / 100);
    ezb_zcl_set_attr_value(
        HA_ENDPOINT,
        EZB_ZCL_CLUSTER_ID_POWER_CONFIG,
        EZB_ZCL_CLUSTER_SERVER,
        EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID,
        EZB_ZCL_STD_MANUF_CODE,              // manufacturer code
        &bat_voltage,
        false
    );
    ESP_LOGI(TAG, "Bateria percent: %d", bat_voltage);

    // BATTERY_PERCENTAGE
    uint8_t bat_percentage = calculate_battery_percentage(battery_raw);
    ezb_zcl_set_attr_value(
        HA_ENDPOINT,
        EZB_ZCL_CLUSTER_ID_POWER_CONFIG,
        EZB_ZCL_CLUSTER_SERVER,
        EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_PERCENTAGE_REMAINING_ID,
        EZB_ZCL_STD_MANUF_CODE,              // manufacturer code
        &bat_percentage,
        false
    );
    ESP_LOGI(TAG, "Bateria percent: %d", bat_percentage);

    heatbeat_counter = 0; // zera o heatbeat sempre que há envio de informações
    esp_zigbee_lock_release();
    ESP_LOGI(TAG, "Reporte enviado ao Z2M");
}

static void esp_zigbee_alarm_bdb_commissioning(alarm_timer_arg_t arg)
{
    esp_zigbee_lock_acquire(portMAX_DELAY);
    (void)ezb_bdb_start_top_level_commissioning(arg);
    esp_zigbee_lock_release();
}

static bool esp_zigbee_app_signal_handler(const ezb_app_signal_t *app_signal)
{
    ezb_app_signal_type_t signal_type = ezb_app_signal_get_type(app_signal);

    switch (signal_type) {
    case EZB_ZDO_SIGNAL_SKIP_STARTUP:
        ESP_LOGI(TAG, "EZB_ZDO_SIGNAL_SKIP_STARTUP");
        ESP_LOGI(TAG, "Initialize Zigbee stack");
        status_led_set_red();
        ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_INITIALIZATION);
        break;
    case EZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case EZB_BDB_SIGNAL_DEVICE_REBOOT: {
        ESP_LOGI(TAG, "EZB_BDB_SIGNAL_DEVICE_FIRST_START e EZB_BDB_SIGNAL_DEVICE_REBOOT");
        ezb_bdb_comm_status_t status = *((ezb_bdb_comm_status_t *)ezb_app_signal_get_params(app_signal));
        if (status == EZB_BDB_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "Device started up in%s factory-reset mode", ezb_bdb_is_factory_new() ? "" : " non");
            if (ezb_bdb_is_factory_new()) {
                status_led_set_red();
                ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
            } else {
                ESP_LOGI(TAG, "Device reboot");
                zigbee_connected = true;
                status_led_off();
            }
        } else {
            ESP_LOGW(TAG, "%s failed with status(0x%02x), please retry", ezb_app_signal_to_string(signal_type), status);
            status_led_set_red();
            alarm_timer_schedule(esp_zigbee_alarm_bdb_commissioning, EZB_BDB_MODE_INITIALIZATION, 1000);
        }
    } break;
    case EZB_BDB_SIGNAL_STEERING: {
        ESP_LOGI(TAG, "EZB_BDB_SIGNAL_STEERING");
        ezb_bdb_comm_status_t status = *((ezb_bdb_comm_status_t *)ezb_app_signal_get_params(app_signal));
        if (status == EZB_BDB_STATUS_SUCCESS) {
            ezb_extpanid_t extended_pan_id;
            ezb_nwk_get_extended_panid(&extended_pan_id);
            ESP_LOGI(TAG, "Joined network successfully: PAN ID(0x%04hx, EXT: 0x%llx), Channel(%d), Short Address(0x%04hx)",
                     ezb_nwk_get_panid(), extended_pan_id.u64, ezb_nwk_get_current_channel(), ezb_nwk_get_short_address());
            zigbee_connected = true;
            status_led_off();
        } else {
            ESP_LOGW(TAG, "Failed to join network with status(0x%02x)", status);
            status_led_set_red();
            alarm_timer_schedule(esp_zigbee_alarm_bdb_commissioning, EZB_BDB_MODE_NETWORK_STEERING, 1000);
        }
    } break;
    case EZB_ZDO_SIGNAL_LEAVE: {
        ESP_LOGI(TAG, "EZB_ZDO_SIGNAL_LEAVE:");
        const ezb_zdo_signal_leave_params_t *leave_params = ezb_app_signal_get_params(app_signal);
        ESP_LOGI(TAG, "Left network successfully with type(0x%02x)", leave_params->leave_type);
        status_led_set_red();
    } break;
    // Rejoin se perder conexão com parent
    case EZB_NWK_SIGNAL_NETWORK_STATUS: {
    const ezb_nwk_signal_network_status_params_t *params =
        ezb_app_signal_get_params(app_signal);

    if (params->status ==
        EZB_NWK_NETWORK_STATUS_PARENT_LINK_FAILURE) {
            ezb_zdo_nwk_mgmt_leave_req_t leave_req = {
                .dst_nwk_addr = ezb_nwk_get_short_address(),
                .field = {
                    .remove_children = false,
                    .rejoin = true,
                },
            };
            ezb_zdo_nwk_mgmt_leave_req(&leave_req);
            zigbee_connected = false;
            ESP_LOGW(TAG, "Parent link failure: requesting rejoin");
        }
    } break;
    case EZB_NWK_SIGNAL_PERMIT_JOIN_STATUS: {
        ESP_LOGI(TAG, "EZB_NWK_SIGNAL_PERMIT_JOIN_STATUS:");
        uint8_t duration = *(uint8_t *)ezb_app_signal_get_params(app_signal);
        if (duration) {
            ESP_LOGI(TAG, "Network(0x%04hx) is open for %d seconds", ezb_nwk_get_panid(), duration);
        } else {
            ESP_LOGW(TAG, "Network(0x%04hx) closed, devices joining not allowed.", ezb_nwk_get_panid());
        }
    } break;
   
    case EZB_ZDO_SIGNAL_DEVICE_UNAVAILABLE: {
        ESP_LOGI(TAG, "EZB_ZDO_SIGNAL_DEVICE_UNAVAILABLE:");
    } break;

    default:
        ESP_LOGI(TAG, "Zigbee APP Signal: %s(type: 0x%02x)", ezb_app_signal_to_string(signal_type), signal_type);
        break;
    }
    return true;
}

static void esp_zigbee_zcl_core_action_handler(ezb_zcl_core_action_callback_id_t callback_id, void *message)
{
    switch (callback_id) {
    case EZB_ZCL_CORE_DEFAULT_RSP_CB_ID: {
        ezb_zcl_cmd_default_rsp_message_t *default_rsp = (ezb_zcl_cmd_default_rsp_message_t *)message;
        ESP_LOGI(TAG, "Received ZCL Default Response with status(0x%02x)", default_rsp->in.status_code);
        reconnect = 0;
    } break;
    default:
        ESP_LOGW(TAG, "ZCL Core Action: ID(0x%04lx)", callback_id);
        break;    
    }
}

esp_err_t esp_zigbee_create_sleepy_metering_device(void)
{   
// ---------- Basic ----------
    ezb_zcl_basic_cluster_server_config_t basic_cfg = {
        .zcl_version  = EZB_ZCL_BASIC_ZCL_VERSION_DEFAULT_VALUE,
        .power_source = EZB_ZCL_BASIC_POWER_SOURCE_BATTERY,
    };
    ezb_zcl_cluster_desc_t basic_desc = ezb_zcl_basic_create_cluster_desc(&basic_cfg, EZB_ZCL_CLUSTER_SERVER);
    ezb_zcl_basic_cluster_desc_add_attr(basic_desc, EZB_ZCL_ATTR_BASIC_MANUFACTURER_NAME_ID,
                                        (void *)"\x0A" ESP_MANUFACTURER_NAME);
    ezb_zcl_basic_cluster_desc_add_attr(basic_desc, EZB_ZCL_ATTR_BASIC_MODEL_IDENTIFIER_ID,
                                        (void *)"\x0A" ESP_MODEL_IDENTIFIER);

        // ---------- Identify ----------
    ezb_zcl_identify_cluster_server_config_t identify_cfg = {
        .identify_time = 0,
    };
    ezb_zcl_cluster_desc_t identify_desc = ezb_zcl_identify_create_cluster_desc(&identify_cfg, EZB_ZCL_CLUSTER_SERVER);

    // ---------- Metering ----------

    ezb_zcl_metering_cluster_server_config_t metering_cfg = {
        .current_summation_delivered = total_voltas,
        .status = EZB_ZCL_METERING_STATUS_DEFAULT_VALUE,
        .unit_of_measure = EZB_ZCL_METERING_UNIT_M3_M3H_BINARY,
        .summation_formatting = 0x12,
        .metering_device_type = EZB_ZCL_METERING_WATER_METERING,
    };
    
    ezb_zcl_cluster_desc_t metering_desc = ezb_zcl_metering_create_cluster_desc(&metering_cfg, EZB_ZCL_CLUSTER_SERVER);


        // ---------- Power configuration ----------

     ezb_zcl_power_config_cluster_server_config_t power_cfg = {
        .mains_voltage = 3,
        .mains_voltage_min_threshold = 0,
        .mains_voltage_max_threshold = 5,
    };

    ezb_zcl_cluster_desc_t power_desc = ezb_zcl_power_config_create_cluster_desc(&power_cfg, EZB_ZCL_CLUSTER_SERVER);

    // Atributos normais (sem reporting)

    ezb_zcl_uint24_t multiplier = 1;
    ezb_zcl_metering_cluster_desc_add_attr(metering_desc,
                                        EZB_ZCL_ATTR_METERING_MULTIPLIER_ID,
                                        &multiplier);

    ezb_zcl_uint24_t divisor = 1000;
    ezb_zcl_metering_cluster_desc_add_attr(metering_desc,
                                        EZB_ZCL_ATTR_METERING_DIVISOR_ID,
                                        &divisor);
    
    // ===== NOVO: HoursInOperation =====
    ezb_zcl_uint24_t hours_init = 0;
    ezb_zcl_metering_cluster_desc_add_attr(metering_desc,
                                       EZB_ZCL_ATTR_METERING_HOURS_IN_OPERATION_ID,
                                       &hours_init);

    // ===== NOVO: Battery % =====
    ezb_zcl_uint24_t battery_percentage_init = 0;
    ezb_zcl_power_config_cluster_desc_add_attr(power_desc,
                                       EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_PERCENTAGE_REMAINING_ID,
                                       &battery_percentage_init);

    // ===== NOVO: Battery voltage =====
    ezb_zcl_uint24_t battery_voltage_init = 0;
    ezb_zcl_power_config_cluster_desc_add_attr(power_desc,
                                       EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID,
                                       &battery_voltage_init);

    // ============================================================
    // ATRIBUTOS REPORTÁVEIS — usando a função genérica
    // ============================================================

    // Current Summation Delivered JÁ EXISTE → só força a flag de reporting

    ezb_zcl_attr_desc_t attr_desc = ezb_zcl_cluster_get_attr_desc(
        metering_desc,
        EZB_ZCL_ATTR_METERING_CURRENT_SUMMATION_DELIVERED_ID,
        EZB_ZCL_STD_MANUF_CODE
    );

    if (attr_desc != EZB_INVALID_ZCL_ATTR_DESC) {
        // Força a flag REPORTING
        ezb_err_t ret = ezb_zcl_attr_desc_set_access(
            attr_desc,
            EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING
        );
        if (ret == EZB_ERR_NONE) {
            ESP_LOGI(TAG, "CurrentSummationDelivered agora é REPORTABLE");
        } else {
            ESP_LOGE(TAG, "Falha ao setar access do CurrentSummationDelivered: 0x%04x", ret);
        }
    } else {
        ESP_LOGE(TAG, "Não encontrou o atributo CurrentSummationDelivered");
    }

    // HOURS_IN_OPERATION JÁ EXISTE → só força a flag de reporting
    ezb_zcl_attr_desc_t hours_attr = ezb_zcl_cluster_get_attr_desc(
        metering_desc,
        EZB_ZCL_ATTR_METERING_HOURS_IN_OPERATION_ID,
        EZB_ZCL_STD_MANUF_CODE
    );

    if (hours_attr != EZB_INVALID_ZCL_ATTR_DESC) {
        ezb_zcl_attr_desc_set_access(hours_attr,
            EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING);
        ESP_LOGI(TAG, "HoursInOperation adicionado e configurado como REPORTABLE");
    }

    // BATTERY % JÁ EXISTE → só força a flag de reporting
    ezb_zcl_attr_desc_t bat_percentage_attr = ezb_zcl_cluster_get_attr_desc(
        power_desc,
        EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_PERCENTAGE_REMAINING_ID,
        EZB_ZCL_STD_MANUF_CODE
    );

    if (bat_percentage_attr != EZB_INVALID_ZCL_ATTR_DESC) {
        ezb_zcl_attr_desc_set_access(bat_percentage_attr,
            EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING);
        ESP_LOGI(TAG, "BATTERY PERCENTAGE adicionado e configurado como REPORTABLE");
    }

    // BATTERY VOLTAGE JÁ EXISTE → só força a flag de reporting
    ezb_zcl_attr_desc_t bat_voltage_attr = ezb_zcl_cluster_get_attr_desc(
        power_desc,
        EZB_ZCL_ATTR_POWER_CONFIG_BATTERY_VOLTAGE_ID,
        EZB_ZCL_STD_MANUF_CODE
    );

    if (bat_voltage_attr != EZB_INVALID_ZCL_ATTR_DESC) {
        ezb_zcl_attr_desc_set_access(bat_voltage_attr,
            EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING);
        ESP_LOGI(TAG, "BATTERY VOLTAGE adicionado e configurado como REPORTABLE");
    }

    // ---------- Endpoint ----------
    ezb_af_ep_config_t ep_config = {
        .ep_id              = HA_ENDPOINT,
        .app_profile_id     = EZB_AF_HA_PROFILE_ID,
        .app_device_id      = EZB_ZHA_METER_INTERFACE_DEVICE_ID,
        .app_device_version = 0,
    };
    ezb_af_ep_desc_t ep_desc = ezb_af_create_endpoint_desc(&ep_config);

    ezb_af_endpoint_add_cluster_desc(ep_desc, basic_desc);
    ezb_af_endpoint_add_cluster_desc(ep_desc, identify_desc);
    ezb_af_endpoint_add_cluster_desc(ep_desc, metering_desc);
    ezb_af_endpoint_add_cluster_desc(ep_desc, power_desc);

    // ---------- Device ----------
    ezb_af_device_desc_t device_desc = ezb_af_create_device_desc();
    ezb_af_device_add_endpoint_desc(device_desc, ep_desc);
    ezb_af_device_desc_register(device_desc);

    ezb_zcl_core_action_handler_register(esp_zigbee_zcl_core_action_handler);

    return ESP_OK;
}

esp_err_t esp_zigbee_setup_commissioning(void)
{
    ezb_aps_secur_enable_distributed_security(false);
    ESP_ERROR_CHECK(ezb_bdb_set_primary_channel_set(ESP_ZIGBEE_PRIMARY_CHANNEL_MASK));
    ESP_ERROR_CHECK(ezb_bdb_set_secondary_channel_set(ESP_ZIGBEE_SECONDARY_CHANNEL_MASK));
    ESP_ERROR_CHECK(ezb_app_signal_add_handler(esp_zigbee_app_signal_handler));
    ezb_nwk_set_rx_on_when_idle(false);

    return ESP_OK;
}

#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
esp_err_t esp_pm_entry_light_sleep_cb(int64_t sleep_time_us, void *arg)
{
    ESP_EARLY_LOGI(TAG, "Enter Light Sleep");
    return ESP_OK;
}

esp_err_t esp_pm_exit_light_sleep_cb(int64_t sleep_time_us, void *arg)
{
    ESP_EARLY_LOGI(TAG, "Exit Light Sleep");
    return ESP_OK;
}

esp_pm_sleep_cbs_register_config_t s_sleep_cbs_config = {
    .enter_cb          = esp_pm_entry_light_sleep_cb,
    .exit_cb           = esp_pm_exit_light_sleep_cb,
    .enter_cb_user_arg = NULL,
    .exit_cb_user_arg  = NULL,
    .enter_cb_prior    = 0,
    .exit_cb_prior     = 0,
};
#endif /* CONFIG_PM_LIGHT_SLEEP_CALLBACKS */

#ifdef CONFIG_PM_ENABLE

#if CONFIG_ESP_SLEEP_DEBUG
static esp_sleep_context_t s_sleep_ctx;
static TimerHandle_t       s_sleep_debug_timer;

static void sleep_debug_timer_cb(TimerHandle_t xTimer)
{
    assert(xTimer);

    ESP_EARLY_LOGI(TAG, "sleep_flags 0x%08lx, trigger: 0x%08lx", s_sleep_ctx.sleep_flags, s_sleep_ctx.wakeup_triggers);
    ESP_EARLY_LOGI(TAG, "PMU_SLEEP_PD_TOP: %s", (s_sleep_ctx.sleep_flags & PMU_SLEEP_PD_TOP) ? "True" : "False");
    ESP_EARLY_LOGI(TAG, "PMU_SLEEP_PD_MODEM: %s", (s_sleep_ctx.sleep_flags & PMU_SLEEP_PD_MODEM) ? "True" : "False");
    ESP_EARLY_LOGI(TAG, "Wakeup source: 0x%04x", esp_sleep_get_wakeup_causes());
}
#endif /* CONFIG_ESP_SLEEP_DEBUG */

static esp_err_t esp_pm_light_sleep_config(void)
{
    esp_err_t rc = ESP_OK;
#if CONFIG_FREERTOS_USE_TICKLESS_IDLE
    int             cur_cpu_freq_mhz = 80;
    esp_pm_config_t pm_config        = {
               .max_freq_mhz       = cur_cpu_freq_mhz,
               .min_freq_mhz       = 40,
               .light_sleep_enable = true,
    };
    rc = esp_pm_configure(&pm_config);
    
#endif /* CONFIG_FREERTOS_USE_TICKLESS_IDLE */

#if CONFIG_ESP_SLEEP_DEBUG
    esp_sleep_set_sleep_context(&s_sleep_ctx);
    esp_log_level_set(TAG, ESP_LOG_DEBUG);
    s_sleep_debug_timer = xTimerCreate("Sleep_xTimer", pdMS_TO_TICKS(20000), pdTRUE, NULL, sleep_debug_timer_cb);
    xTimerStart(s_sleep_debug_timer, 0);
#endif /* CONFIG_ESP_SLEEP_DEBUG */

#if CONFIG_PM_LIGHT_SLEEP_CALLBACKS
    rc == ESP_OK ? esp_pm_light_sleep_register_cbs(&s_sleep_cbs_config) : rc;
#endif /* CONFIG_PM_LIGHT_SLEEP_CALLBACKS */
    return rc;
}
#endif /* CONFIG_PM_ENABLE */

static void esp_zigbee_stack_main_task(void *pvParameters)
{
    esp_zigbee_config_t config = ESP_ZIGBEE_DEFAULT_CONFIG();

    ESP_ERROR_CHECK(esp_zigbee_init(&config));

    ESP_ERROR_CHECK(esp_zigbee_setup_commissioning());

    ESP_ERROR_CHECK(esp_zigbee_create_sleepy_metering_device());

    ESP_ERROR_CHECK(esp_zigbee_start(false));

    esp_zigbee_launch_mainloop();

    esp_zigbee_deinit();

    vTaskDelete(NULL);
}

void app_main(void)
{
    check_factory_reset_button();
    rf_antenna_external_init();

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // NVS da stack Zigbee (obrigatório em v2.x)
    ESP_ERROR_CHECK(nvs_flash_init_partition(ESP_ZIGBEE_STORAGE_PARTITION_NAME));

    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "Hidrômetro CNY70 + Zigbee (SDK v2.x) - Iniciando");
    ESP_LOGI(TAG, "========================================");

    status_led_init();
    status_led_set_red();

    carregar_total_voltas();
    cny70_led_init();
    adc_init();

#ifdef CONFIG_PM_ENABLE
    ESP_ERROR_CHECK(esp_pm_light_sleep_config());
#endif

    ESP_LOGI(TAG, "Start ESP Zigbee Stack");
    xTaskCreate(adc_task, "cny70_adc_task", 3072, NULL, 5, NULL);
    xTaskCreate(esp_zigbee_stack_main_task, "Zigbee_main", 4096, NULL, 5, NULL);
}
