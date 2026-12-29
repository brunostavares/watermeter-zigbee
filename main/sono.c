#include "sono.h"

#include "esp_attr.h"
#include "esp_pm.h"
#include "esp_sleep.h"
#include "esp_timer.h"
#include "esp_private/esp_pmu.h"
#include "esp_private/esp_sleep_internal.h"
#include "freertos/FreeRTOS.h"

static portMUX_TYPE        s_mux = portMUX_INITIALIZER_UNLOCKED;
static esp_sleep_context_t s_ctx;          // preenchido pelo ESP-IDF a cada light sleep
static int64_t             s_inicio_us = 0; // início da janela
static int64_t             s_total_us = 0;
static int64_t             s_profundo_us = 0;

// Roda na task IDLE logo depois de acordar: curta e sem nada que bloqueie.
static IRAM_ATTR esp_err_t ao_acordar(int64_t dormiu_us, void *arg)
{
    // dormiu_us = 0: nem tentou dormir. Resultado diferente de ESP_OK: o sleep foi recusado.
    if (dormiu_us > 0 && s_ctx.sleep_request_result == ESP_OK) {
        portENTER_CRITICAL(&s_mux);
        s_total_us += dormiu_us;
        if (s_ctx.sleep_flags & PMU_SLEEP_PD_TOP) {
            s_profundo_us += dormiu_us;
        }
        portEXIT_CRITICAL(&s_mux);
    }
    return ESP_OK;
}

esp_err_t sono_init(void)
{
    esp_pm_sleep_cbs_register_config_t cbs = {
        .exit_cb = ao_acordar,
    };
    esp_sleep_set_sleep_context(&s_ctx);
    sono_reinicia();
    return esp_pm_light_sleep_register_cbs(&cbs);
}

void sono_reinicia(void)
{
    portENTER_CRITICAL(&s_mux);
    s_inicio_us   = esp_timer_get_time();
    s_total_us    = 0;
    s_profundo_us = 0;
    portEXIT_CRITICAL(&s_mux);
}

static uint16_t centesimos(int64_t parte_us, int64_t janela_us)
{
    int64_t v = parte_us * 10000 / janela_us;
    return v > 10000 ? 10000 : (uint16_t)v;
}

bool sono_mede(uint32_t min_s, uint16_t *total, uint16_t *profundo)
{
    portENTER_CRITICAL(&s_mux);
    int64_t janela_us   = esp_timer_get_time() - s_inicio_us;
    int64_t total_us    = s_total_us;
    int64_t profundo_us = s_profundo_us;
    portEXIT_CRITICAL(&s_mux);

    if (janela_us <= 0 || janela_us < (int64_t)min_s * 1000000) {
        return false;
    }
    *total    = centesimos(total_us, janela_us);
    *profundo = centesimos(profundo_us, janela_us);
    sono_reinicia();
    return true;
}
