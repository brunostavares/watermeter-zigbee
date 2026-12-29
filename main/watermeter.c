#include <stdlib.h>

#include "esp_check.h"
#include "esp_system.h"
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
#include "esp_task_wdt.h"
#include <sys/param.h>

#include "alarm_timer.h"

#include "esp_zigbee.h"

#include "watermeter.h"
#include "ota_zigbee.h"
#include "reset_motivo.h"

#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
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

// ============================================================ //
// CONFIGURAÇÕES E PINOS
// ============================================================ //
#define HA_ENDPOINT             1
#define ESP_MANUFACTURER_NAME   "TavaresLAB"
#define ESP_MODEL_IDENTIFIER    "WaterMeter"

#define CNY70_LED_GPIO          GPIO_NUM_1     // D1: LED IR do CNY70 (LOW = aceso)
#define ADC_UNIT_USED           ADC_UNIT_1
#define CNY70_ADC_CHANNEL       ADC_CHANNEL_0  // GPIO0 (D0/A0): fototransistor do CNY70
#define BATTERY_ADC_CHANNEL     ADC_CHANNEL_2  // GPIO2 (D2/A2): bateria via divisor 1:2
#define BATTERY_DIVISOR         2              // tensão da bateria = tensão no pino x 2
#define BATTERY_ADC_SAMPLES     8              // média de leituras da bateria

// Tensão da bateria em mV (o BatteryVoltage padrão do ZCL só tem resolução de 100 mV).
// Atributo do fabricante no cluster Power Configuration (genPowerCfg):
//   ID 0xF000, tipo uint16 (0x21), manufacturer code 0x131B (watermeter.h). Arredondado para 10 mV.
#define ATTR_BATTERY_MV_ID          0xF000
#define BATTERY_MV_RESOLUCAO        10

// Motivo do último reset (reset_motivo.h). Atributo do fabricante no cluster Metering:
//   ID 0xF001, tipo enum8 (0x30), manufacturer code 0x131B.
#define ATTR_RESET_MOTIVO_ID        0xF001

// Limites do CNY70 (Histerese)
#define ADC_TRUE_LIMIT          300
#define ADC_FALSE_LIMIT         1000

// Amostragem adaptativa do CNY70: 10 s em repouso; 5 s durante 1 min após qualquer
// transição (água correndo), para não perder voltas com vazão alta.
#define LEITURA_INTERVALO_MS        10000
#define LEITURA_INTERVALO_RAPIDO_MS 5000
#define LEITURA_RAPIDA_DURACAO_S    60
#define LED_ESTABILIZACAO_US    500
#define INTERVALO_HEATBEAT_S    3600            // grava os valores atuais nos atributos a cada 1 h
#define INTERVALO_RECONNECT_S   (4 * 3600 + 600) // 4h10 sem ZCL Response => reinicia o ESP
                                                 // (sem consumo, o device só fala a cada ~2 h: tolera perder 1 report)

// Recuperação de rede (rejoin) com backoff exponencial
#define REJOIN_BACKOFF_MIN_MS   1000            // 1 s
#define REJOIN_BACKOFF_MAX_MS   (5 * 60 * 1000) // 5 min (economiza bateria com a rede fora)
#define REJOIN_GRACE_MS         5000            // espera antes do 1º rejoin após PARENT_LOST

// Rejoin antecipado: não espera o PARENT_LOST (64 min) nem o watchdog de 4h10.
//  1. Falhas seguidas ao falar com o parent por 5 min  => rejoin (ex.: roteador desligado)
//  2. 2h15 sem ZCL Response, mesmo sem falhas          => rejoin (rede de segurança: sem
//     consumo o device só fala a cada ~2 h)
//  3. Rejoin não resolveu em 15 min                    => reinicia o ESP (rejoin limpo no boot)
#define LINK_FALHA_INTERVALO_S  16              // falhas com até 16 s entre si = mesma sequência (poll a cada 7 s:
                                                // tolera um poll sem aviso; mude junto com ZED_KEEP_ALIVE_MS)
#define LINK_FALHA_DURACAO_S    (5 * 60)
#define INTERVALO_REJOIN_S      (2 * 3600 + 900)
#define REJOIN_LIMITE_S         (15 * 60)
#define LINK_ESTAVEL_S          60              // 1 min sem falhas contínuas após o rejoin = recuperado
// O Task WDT (CONFIG_ESP_TASK_WDT_*) reinicia o ESP se a adc_task travar (ex.: preso no lock do Zigbee)

// Incremento por volta detectada (10 Litros)
#define INCREMENTO_LITROS       10

#define NVS_NAMESPACE           "water_meter"
#define NVS_KEY_VOLTAS          "total_voltas"

#define BATTERY_100_PERCENT     1900
#define BATTERY_0_PERCENT       1500

#define RF_SWITCH_ENABLE_GPIO   GPIO_NUM_3
#define RF_ANT_SELECT_GPIO      GPIO_NUM_14

static adc_oneshot_unit_handle_t adc_handle = NULL; // só existe durante uma leitura (ver adc_abre)
static adc_cali_handle_t adc_cali_battery = NULL; // NULL = sem calibração disponível

// ============================================================ //
// VARIÁVEIS DE ESTADO E MEDIÇÃO
// ============================================================ //
static volatile int adc_raw = 0;
static volatile bool cny_estado = false;
static volatile uint64_t total_voltas = 0; // Total acumulado em Litros
static volatile bool estado_inicializado = false;
// true após esp_zigbee_start(): a partir daí o lock e a API ZCL podem ser usados.
// Nunca volta a false. Gravar atributos com a rede fora é inofensivo (só atualiza o
// valor local; a stack envia nos próximos reports quando a rede voltar).
static volatile bool zigbee_stack_ready = false;
static volatile uint8_t battery_percentage = 100;
// Marcas de tempo em segundos desde o boot (uint32: leitura/escrita atômica no RISC-V de 32 bits)
static volatile uint32_t last_heartbeat_s = 0;   // último envio de valores (heartbeat ou volta)
static volatile uint32_t last_network_ok_s = 0;  // última prova de rede OK (ZCL Response/rejoin)
static volatile uint32_t last_zcl_ok_s = 0;      // última resposta real do coordenador (ZCL Response/OTA)
static volatile bool rejoin_pending = false;          // já existe um rejoin agendado/em curso
static uint32_t rejoin_backoff_ms = REJOIN_BACKOFF_MIN_MS; // só acessado no contexto da stack Zigbee/alarme
// Sequência de falhas de comunicação com o parent (0 = nenhuma). Escrito pela stack Zigbee.
static volatile uint32_t link_falha_inicio_s = 0;
static volatile uint32_t link_falha_ultima_s = 0;
static volatile bool rede_ok_neste_boot = false;      // já entrou na rede desde o boot
static uint32_t recuperacao_inicio_s = 0;             // rejoin antecipado em curso (0 = não). Só na adc_task
static uint32_t recuperacao_ok_s = 0;                 // quando a rede voltou a responder. Só na adc_task

portMUX_TYPE meter_mux = portMUX_INITIALIZER_UNLOCKED;

// Protótipo
static void report_zigbee_measurement(uint64_t current_volume);
static void verificar_rede(void);

static const char *TAG = "LIGHT_SLEEP_END_DEVICE";

// Segundos desde o boot. O esp_timer continua contando durante o light sleep.
static inline uint32_t uptime_s(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000LL);
}

// HoursInOperation (atributo 0x0202 do Metering): horas desde o último reset/boot.
static inline uint32_t hours_in_operation(void)
{
    return uptime_s() / 3600;
}

// Registra que a rede respondeu (ZCL Response ou rejoin).
static inline void network_ok_feed(void)
{
    last_network_ok_s = uptime_s();
}

// Registra uma resposta real do coordenador (zera o watchdog de 4h10).
static inline void zcl_ok_feed(void)
{
    last_zcl_ok_s = uptime_s();
    network_ok_feed();
}

// Leitura consistente do total (uint64 não é atômico no RISC-V de 32 bits).
static uint64_t get_total_voltas(void)
{
    uint64_t total;
    portENTER_CRITICAL(&meter_mux);
    total = total_voltas;
    portEXIT_CRITICAL(&meter_mux);
    return total;
}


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
    ESP_LOGI(TAG, "LED IR (GPIO1/D1) configurado.");
}

// Libera o ADC. Enquanto a unidade existe, o driver do ESP-IDF 5.4 mantém ligados os domínios
// TOP e MODEM durante o light sleep, o que anula o CONFIG_PM_POWER_DOWN_PERIPHERAL_IN_LIGHT_SLEEP
// (datasheet do ESP32-C6: 180 uA em vez de 35 uA). Por isso ela é criada e apagada a cada leitura.
static void adc_fecha(void)
{
    if (adc_handle != NULL) {
        adc_oneshot_del_unit(adc_handle);
        adc_handle = NULL;
    }
}

// Cria a unidade do ADC e configura os canais. Sempre feche com adc_fecha() antes de dormir.
// Usado só no boot e pela adc_task, nunca ao mesmo tempo: não precisa de lock.
static esp_err_t adc_abre(void)
{
    adc_oneshot_unit_init_cfg_t init_config = {
        .unit_id = ADC_UNIT_USED
    };
    esp_err_t ret = adc_oneshot_new_unit(&init_config, &adc_handle);
    if (ret != ESP_OK) {
        adc_handle = NULL;
        return ret;
    }

    adc_oneshot_chan_cfg_t config = {
        .bitwidth = ADC_BITWIDTH_DEFAULT,
        .atten = ADC_ATTEN_DB_12
    };
    ret = adc_oneshot_config_channel(adc_handle, CNY70_ADC_CHANNEL, &config);
    if (ret == ESP_OK) {
        ret = adc_oneshot_config_channel(adc_handle, BATTERY_ADC_CHANNEL, &config);
    }
    if (ret != ESP_OK) {
        adc_fecha();
    }
    return ret;
}

static void adc_init(void)
{
    // Confere a configuração uma vez no boot; as leituras abrem e fecham o ADC sozinhas
    ESP_ERROR_CHECK(adc_abre());
    adc_fecha();
    ESP_LOGI(TAG, "ADC configurado: GPIO0 (CNY70) + GPIO2 (bateria)");

    // Calibração (curve fitting, eFuse de fábrica) para converter a leitura da bateria em mV.
    adc_cali_curve_fitting_config_t cali_config = {
        .unit_id  = ADC_UNIT_USED,
        .atten    = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    esp_err_t ret = adc_cali_create_scheme_curve_fitting(&cali_config, &adc_cali_battery);
    if (ret != ESP_OK) {
        adc_cali_battery = NULL;
        ESP_LOGW(TAG, "Calibração do ADC indisponível (%s): tensão da bateria sem calibração",
                 esp_err_to_name(ret));
    }
}

// Lê a bateria com média de BATTERY_ADC_SAMPLES amostras.
// raw_avg: média bruta (usada no cálculo de % existente); mv_battery: tensão da bateria em mV.
// Retorna false se nenhuma leitura deu certo.
static bool read_battery(int *raw_avg, int *mv_battery)
{
    int sum = 0, n = 0;

    esp_err_t ret = adc_abre();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Falha ao abrir o ADC para a bateria: %s", esp_err_to_name(ret));
        return false;
    }
    for (int i = 0; i < BATTERY_ADC_SAMPLES; i++) {
        int raw = 0;
        if (adc_oneshot_read(adc_handle, BATTERY_ADC_CHANNEL, &raw) == ESP_OK) {
            sum += raw;
            n++;
        }
    }
    adc_fecha();
    if (n == 0) {
        ESP_LOGE(TAG, "Falha em todas as leituras do ADC da bateria");
        return false;
    }
    *raw_avg = sum / n;

    int mv_pin = 0;
    if (adc_cali_battery && adc_cali_raw_to_voltage(adc_cali_battery, *raw_avg, &mv_pin) == ESP_OK) {
        *mv_battery = mv_pin * BATTERY_DIVISOR;
    } else {
        // Sem calibração: mantém a aproximação antiga (raw ~ mV)
        *mv_battery = *raw_avg * BATTERY_DIVISOR;
    }
    return true;
}

// ============================================================ //
// TAREFA DE LEITURA DO SENSOR CNY70 (10 s EM REPOUSO / 5 s COM ÁGUA CORRENDO)
// ============================================================ //
static void adc_task(void *pvParameters)
{
    // Inscreve esta task no Task WDT: se ela travar (ex.: esperando o lock do Zigbee
    // para sempre), o WDT dispara e reinicia o ESP. Antes, um travamento aqui também
    // desligava o watchdog "reconnect", que roda neste mesmo loop.
    esp_err_t wdt_ret = esp_task_wdt_add(NULL);
    if (wdt_ret != ESP_OK) {
        ESP_LOGE(TAG, "Falha ao inscrever adc_task no Task WDT: %s", esp_err_to_name(wdt_ret));
    }

    uint32_t leitura_rapida_ate_s = 0; // até quando amostrar a cada 5 s

    while (1) {
        esp_task_wdt_reset();
        int raw = 0;

    #if CONFIG_ESP_SLEEP_DEBUG
        esp_pm_dump_locks(stdout);
    #endif /* CONFIG_ESP_SLEEP_DEBUG */

        // 1. Abre o ADC antes de acender o LED, para o LED ficar aceso o mínimo possível
        esp_err_t ret = adc_abre();
        if (ret == ESP_OK) {
            // 2. Liga o LED IR (GPIO1 LOW) e espera a emissão estabilizar
            gpio_set_level(CNY70_LED_GPIO, 0);
            esp_rom_delay_us(LED_ESTABILIZACAO_US);

            // 3. Efetua a leitura do ADC
            ret = adc_oneshot_read(adc_handle, CNY70_ADC_CHANNEL, &raw);

            // 4. Desliga o LED IR imediatamente (GPIO1 HIGH) e libera o ADC para o light sleep
            gpio_set_level(CNY70_LED_GPIO, 1);
            adc_fecha();
        }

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
                // Qualquer transição = água correndo: amostra a cada 5 s pelo próximo 1 min
                if (novo_estado != cny_estado) {
                    leitura_rapida_ate_s = uptime_s() + LEITURA_RAPIDA_DURACAO_S;
                }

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

        uint32_t agora_s = uptime_s();

        // Heartbeat: 1 h depois do último envio (volta ou heartbeat)
        if ((agora_s - last_heartbeat_s) >= INTERVALO_HEATBEAT_S) {
            ESP_LOGI(TAG, ">>> Enviando Heatbeat...");
            report_zigbee_measurement(get_total_voltas());
        }

        ota_zigbee_tick();
        verificar_rede();

        // Último recurso, watchdog de reconexão: last_zcl_ok_s só é atualizado por
        // resposta real do coordenador, não pelo "sucesso" de um rejoin
        if (!ota_zigbee_active() && (uptime_s() - last_zcl_ok_s) >= INTERVALO_RECONNECT_S) {
            ESP_LOGE(TAG, ">>> REINICIANDO ESP");
            reset_motivo_restart(RESET_SEM_RESPOSTA);
        }

        uint32_t intervalo_ms = ((int32_t)(leitura_rapida_ate_s - agora_s) > 0)
                                    ? LEITURA_INTERVALO_RAPIDO_MS
                                    : LEITURA_INTERVALO_MS;
        vTaskDelay(pdMS_TO_TICKS(intervalo_ms));
    }
}

// ============================================================ //
// ENVIO ZIGBEE (CLUSTER METERING / ZIGBEE2MQTT)
// ============================================================ //

static void report_zigbee_measurement(uint64_t current_volume)
{
    if (!zigbee_stack_ready) {
        return; // stack ainda não inicializada (boot): o lock do Zigbee não existe
    }

    ezb_zcl_uint48_t volume_total_u48 = (ezb_zcl_uint48_t)(current_volume & 0xFFFFFFFFFFFFULL);

    // Leitura da bateria (média de BATTERY_ADC_SAMPLES amostras, tensão calibrada)
    int battery_raw = 0;
    int battery_mv  = 0;
    bool battery_ok = read_battery(&battery_raw, &battery_mv);
    ESP_LOGI(TAG, "Bateria: raw=%d | %d mV", battery_raw, battery_mv);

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
    // HOURS_IN_OPERATION (horas desde o último boot, via esp_timer)
    uint32_t value = hours_in_operation();
    ezb_zcl_set_attr_value(
        HA_ENDPOINT,
        EZB_ZCL_CLUSTER_ID_METERING,
        EZB_ZCL_CLUSTER_SERVER,
        EZB_ZCL_ATTR_METERING_HOURS_IN_OPERATION_ID,
        0,              // manufacturer code
        &value,
        false
    );

    if (battery_ok) {
        // BATTERY mV (atributo do fabricante), arredondado para BATTERY_MV_RESOLUCAO
        int mv_rounded = ((battery_mv + BATTERY_MV_RESOLUCAO / 2) / BATTERY_MV_RESOLUCAO) * BATTERY_MV_RESOLUCAO;
        uint16_t bat_mv = (uint16_t)MIN(MAX(mv_rounded, 0), 0xFFFF);
        ezb_zcl_set_attr_value(
            HA_ENDPOINT,
            EZB_ZCL_CLUSTER_ID_POWER_CONFIG,
            EZB_ZCL_CLUSTER_SERVER,
            ATTR_BATTERY_MV_ID,
            WATERMETER_MANUF_CODE,
            &bat_mv,
            false
        );
        ESP_LOGI(TAG, "Bateria tensão: %u mV", bat_mv);

        // BATTERY_PERCENTAGE (cálculo inalterado: mesma escala bruta de antes, agora com média)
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
    }

    last_heartbeat_s = uptime_s(); // reinicia a contagem do heartbeat a cada envio
    esp_zigbee_lock_release();
    ESP_LOGI(TAG, "Reporte enviado ao Z2M");
}

// ============================================================ //
// RECUPERAÇÃO DE REDE (REJOIN)
// ============================================================ //

static void esp_zigbee_alarm_bdb_commissioning(alarm_timer_arg_t arg)
{
    esp_zigbee_lock_acquire(portMAX_DELAY);
    ezb_err_t ret = ezb_bdb_start_top_level_commissioning(arg);
    esp_zigbee_lock_release();

    if (ret != EZB_ERR_NONE) {
        // A stack recusou iniciar o commissioning (estado inválido/ocupada).
        // O reboot é o caminho documentado de recuperação: um device que já entrou
        // na rede tenta o rejoin automaticamente na inicialização.
        ESP_LOGE(TAG, "BDB commissioning(mode 0x%02x) recusado (0x%04x): reiniciando ESP",
                 (unsigned)arg, (unsigned)ret);
        reset_motivo_restart(RESET_COMMISSIONING);
    }
}

// Entrou/voltou para a rede: zera todo o estado de recuperação.
static void zigbee_on_network_ready(void)
{
    rejoin_pending    = false;
    rejoin_backoff_ms = REJOIN_BACKOFF_MIN_MS;
    link_falha_inicio_s = 0;
    link_falha_ultima_s = 0;
    rede_ok_neste_boot  = true;
    network_ok_feed();
    ota_zigbee_on_network_ready();

    // Publica o motivo do último reset. O atributo nasce em 0 (desconhecido) e só recebe o
    // valor aqui, com a rede pronta: a mudança dispara o report. Sem lock: contexto da stack.
    uint8_t motivo = reset_motivo_get();
    ezb_zcl_set_attr_value(HA_ENDPOINT, EZB_ZCL_CLUSTER_ID_METERING, EZB_ZCL_CLUSTER_SERVER, ATTR_RESET_MOTIVO_ID,
                           WATERMETER_MANUF_CODE, &motivo, false);
}

// Registra uma falha ao transmitir/consultar o parent (contexto da stack Zigbee).
static void link_falha_registra(void)
{
    uint32_t agora = MAX(uptime_s(), 1); // 0 significa "nenhuma"
    if (link_falha_ultima_s == 0 || (agora - link_falha_ultima_s) > LINK_FALHA_INTERVALO_S) {
        link_falha_inicio_s = agora; // começou uma sequência nova
        ESP_LOGW(TAG, "Falha de comunicação com o parent");
    }
    link_falha_ultima_s = agora;
}

// Agenda uma nova tentativa de commissioning com backoff exponencial (1 s -> 5 min).
// mode: EZB_BDB_MODE_INITIALIZATION (rejoin na rede conhecida) ou
//       EZB_BDB_MODE_NETWORK_STEERING (join como device novo).
static void zigbee_schedule_retry(alarm_timer_arg_t mode, uint32_t delay_ms)
{
    rejoin_pending = true;

    ESP_LOGW(TAG, "Nova tentativa de commissioning(mode 0x%02x) em %lu ms",
             (unsigned)mode, (unsigned long)delay_ms);

    if (alarm_timer_schedule(esp_zigbee_alarm_bdb_commissioning, mode, delay_ms) != ESP_OK) {
        ESP_LOGE(TAG, "Falha ao agendar o retry: reiniciando ESP");
        reset_motivo_restart(RESET_SEM_MEMORIA);
    }
}

// Retry após falha: usa o backoff atual e dobra para a próxima vez.
static void zigbee_retry_with_backoff(alarm_timer_arg_t mode)
{
    uint32_t delay_ms = rejoin_backoff_ms;
    rejoin_backoff_ms = MIN(rejoin_backoff_ms * 2, REJOIN_BACKOFF_MAX_MS);
    zigbee_schedule_retry(mode, delay_ms);
}

// Rejoin antecipado (ver LINK_FALHA_* e INTERVALO_REJOIN_S). Chamado pela adc_task a cada leitura.
static void verificar_rede(void)
{
    // Antes do 1º join/rejoin deste boot quem insiste é o backoff do commissioning.
    // Durante um OTA o próprio download prova que a rede está viva.
    if (!zigbee_stack_ready || !rede_ok_neste_boot || ota_zigbee_active()) {
        return;
    }

    esp_zigbee_lock_acquire(portMAX_DELAY);
    uint32_t agora_s = uptime_s();

    // Duração da sequência de falhas em curso (0 = o parent está respondendo)
    uint32_t falhando_s = 0;
    if (link_falha_ultima_s != 0 && (agora_s - link_falha_ultima_s) <= LINK_FALHA_INTERVALO_S) {
        falhando_s = agora_s - link_falha_inicio_s;
    }

    if (recuperacao_inicio_s != 0 && recuperacao_ok_s == 0 && last_network_ok_s > recuperacao_inicio_s) {
        recuperacao_ok_s = agora_s;
    }

    if (recuperacao_inicio_s == 0) {
        bool link_caiu    = falhando_s >= LINK_FALHA_DURACAO_S;
        bool sem_resposta = (agora_s - last_network_ok_s) >= INTERVALO_REJOIN_S;

        if (link_caiu || sem_resposta) {
            ESP_LOGW(TAG, "Rejoin antecipado: %s", link_caiu ? "parent não responde" : "sem ZCL Response");
            recuperacao_inicio_s = agora_s;
            recuperacao_ok_s     = 0;
            if (!rejoin_pending) { // o PARENT_LOST pode ter agendado antes
                zigbee_schedule_retry(EZB_BDB_MODE_INITIALIZATION, REJOIN_GRACE_MS);
            }
        }
    } else if (recuperacao_ok_s != 0 && falhando_s < LINK_ESTAVEL_S / 2 && (agora_s - recuperacao_ok_s) >= LINK_ESTAVEL_S) {
        // Só vale se o link ficou estável: a stack pode responder "sucesso" sem trocar de parent
        ESP_LOGI(TAG, "Rede recuperada pelo rejoin");
        recuperacao_inicio_s = 0;
    } else if ((agora_s - recuperacao_inicio_s) >= REJOIN_LIMITE_S) {
        // Reinicia no máximo uma vez por queda: no próximo boot rede_ok_neste_boot começa
        // em false, e com a rede fora só o backoff (até 5 min) e o watchdog de 4h10 atuam.
        ESP_LOGE(TAG, "Rejoin não resolveu em %d min: reiniciando ESP", REJOIN_LIMITE_S / 60);
        reset_motivo_restart(RESET_REJOIN_FALHOU);
    }
    esp_zigbee_lock_release();
}

static bool esp_zigbee_app_signal_handler(const ezb_app_signal_t *app_signal)
{
    ezb_app_signal_type_t signal_type = ezb_app_signal_get_type(app_signal);

    switch (signal_type) {
    case EZB_ZDO_SIGNAL_SKIP_STARTUP:
        ESP_LOGI(TAG, "EZB_ZDO_SIGNAL_SKIP_STARTUP");
        ESP_LOGI(TAG, "Initialize Zigbee stack");
        ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_INITIALIZATION);
        break;
    case EZB_BDB_SIGNAL_DEVICE_FIRST_START:
    case EZB_BDB_SIGNAL_DEVICE_REBOOT: {
        ESP_LOGI(TAG, "EZB_BDB_SIGNAL_DEVICE_FIRST_START e EZB_BDB_SIGNAL_DEVICE_REBOOT");
        ezb_bdb_comm_status_t status = *((ezb_bdb_comm_status_t *)ezb_app_signal_get_params(app_signal));
        if (status == EZB_BDB_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "Device started up in%s factory-reset mode", ezb_bdb_is_factory_new() ? "" : " non");
            if (ezb_bdb_is_factory_new()) {
                ezb_bdb_start_top_level_commissioning(EZB_BDB_MODE_NETWORK_STEERING);
            } else {
                // Rejoin bem-sucedido (no boot ou numa recuperação após perder o parent)
                ESP_LOGI(TAG, "Device reboot/rejoin OK: Short Address(0x%04hx), Channel(%d)",
                         ezb_nwk_get_short_address(), ezb_nwk_get_current_channel());
                zigbee_on_network_ready();
            }
        } else {
            // Rede indisponível (ex.: coordenador desligado). Tenta de novo com backoff,
            // sem martelar o rádio a cada 1 s enquanto a rede estiver fora.
            ESP_LOGW(TAG, "%s failed with status(0x%02x), retrying", ezb_app_signal_to_string(signal_type), status);
            zigbee_retry_with_backoff(EZB_BDB_MODE_INITIALIZATION);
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
            zigbee_on_network_ready();
        } else {
            ESP_LOGW(TAG, "Failed to join network with status(0x%02x)", status);
            zigbee_retry_with_backoff(EZB_BDB_MODE_NETWORK_STEERING);
        }
    } break;
    case EZB_ZDO_SIGNAL_LEAVE: {
        ESP_LOGI(TAG, "EZB_ZDO_SIGNAL_LEAVE:");
        const ezb_zdo_signal_leave_params_t *leave_params = ezb_app_signal_get_params(app_signal);
        ESP_LOGI(TAG, "Left network successfully with type(0x%02x)", leave_params->leave_type);
        // Saiu da rede (ex.: removido pelo Z2M). Fica fora até um novo pareamento:
        // para parear de novo, apague a flash pela USB (idf.py erase-flash) e grave o firmware.
    } break;
    // Parent perdido de verdade: o keep-alive falhou durante um ED timeout inteiro (64 min).
    // Faz o rejoin pela inicialização BDB, que na esp-zigbee-lib 2.0.5 tenta secure rejoin e
    // TC rejoin em todos os canais; falhas seguem com backoff até a rede voltar.
    case EZB_ZDO_SIGNAL_PARENT_LOST:
        if (!rejoin_pending) {
            ESP_LOGW(TAG, "EZB_ZDO_SIGNAL_PARENT_LOST: agendando rejoin");
            zigbee_schedule_retry(EZB_BDB_MODE_INITIALIZATION, REJOIN_GRACE_MS);
        }
        break;
    // Falhas de poll/envio ao parent (na 2.0.5, a cada falha). Isoladas são transitórias;
    // em sequência por 5 min disparam o rejoin antecipado (ver verificar_rede).
    case EZB_NWK_SIGNAL_NETWORK_STATUS: {
        const ezb_nwk_signal_network_status_params_t *params = ezb_app_signal_get_params(app_signal);
        if (params->status == EZB_NWK_NETWORK_STATUS_PARENT_LINK_FAILURE) {
            link_falha_registra();
        } else {
            ESP_LOGI(TAG, "NWK network status(0x%02x)", params->status);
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
    if (ota_zigbee_action_handler(callback_id, message)) {
        zcl_ok_feed(); // o servidor OTA respondeu: a rede está viva
        return;
    }

    switch (callback_id) {
    case EZB_ZCL_CORE_DEFAULT_RSP_CB_ID: {
        ezb_zcl_cmd_default_rsp_message_t *default_rsp = (ezb_zcl_cmd_default_rsp_message_t *)message;
        ESP_LOGI(TAG, "Received ZCL Default Response with status(0x%02x)", default_rsp->in.status_code);
        zcl_ok_feed();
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
        .current_summation_delivered = get_total_voltas(), // lido da task do Zigbee: usa o mux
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

    // BATTERY VOLTAGE em mV (atributo do fabricante, reportável)
    uint16_t battery_mv_init = 0;
    ezb_err_t mv_ret = ezb_zcl_cluster_desc_add_manuf_attr(
        power_desc,
        ATTR_BATTERY_MV_ID,
        EZB_ZCL_ATTR_TYPE_UINT16,
        EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING,
        WATERMETER_MANUF_CODE,
        &battery_mv_init
    );
    if (mv_ret == EZB_ERR_NONE) {
        ESP_LOGI(TAG, "BATTERY mV (0xF000, manuf 0x131B) adicionado e configurado como REPORTABLE");
    } else {
        ESP_LOGE(TAG, "Falha ao adicionar o atributo de bateria em mV: 0x%04x", (unsigned)mv_ret);
    }

    // MOTIVO DO ÚLTIMO RESET (atributo do fabricante, reportável)
    uint8_t reset_motivo_init_val = ESP_RST_UNKNOWN;
    ezb_err_t reset_ret = ezb_zcl_cluster_desc_add_manuf_attr(
        metering_desc,
        ATTR_RESET_MOTIVO_ID,
        EZB_ZCL_ATTR_TYPE_ENUM8,
        EZB_ZCL_ATTR_ACCESS_READ | EZB_ZCL_ATTR_ACCESS_REPORTING,
        WATERMETER_MANUF_CODE,
        &reset_motivo_init_val
    );
    if (reset_ret != EZB_ERR_NONE) {
        ESP_LOGE(TAG, "Falha ao adicionar o atributo do motivo do reset: 0x%04x", (unsigned)reset_ret);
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
    ESP_ERROR_CHECK(ota_zigbee_add_cluster(ep_desc));

    // ---------- Device ----------
    ezb_af_device_desc_t device_desc = ezb_af_create_device_desc();
    ezb_af_device_add_endpoint_desc(device_desc, ep_desc);
    ezb_af_device_desc_register(device_desc);
    ota_zigbee_setup(HA_ENDPOINT);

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

    // Stack inicializada: a adc_task já pode usar o lock e gravar atributos.
    zigbee_stack_ready = true;

    esp_zigbee_launch_mainloop();

    esp_zigbee_deinit();

    vTaskDelete(NULL);
}

void app_main(void)
{
    reset_motivo_init();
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

    carregar_total_voltas();
    cny70_led_init();
    adc_init();

#ifdef CONFIG_PM_ENABLE
    ESP_ERROR_CHECK(esp_pm_light_sleep_config());
#endif

    ESP_LOGI(TAG, "Start ESP Zigbee Stack");
    xTaskCreate(adc_task, "cny70_adc_task", 4096, NULL, 5, NULL);
    // 8 KB: a gravação e a conferência do OTA rodam dentro desta task
    xTaskCreate(esp_zigbee_stack_main_task, "Zigbee_main", 8192, NULL, 5, NULL);
}
