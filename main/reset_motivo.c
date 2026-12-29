#include "reset_motivo.h"

#include "esp_attr.h"
#include "esp_ota_ops.h"
#include "esp_system.h"

#define RESET_MAGIC 0x574D5253UL // "WMRS": o conteúdo da RTC é lixo depois de ligar

static RTC_NOINIT_ATTR uint32_t s_rtc_magic;
static RTC_NOINIT_ATTR uint32_t s_rtc_motivo;
static uint8_t s_motivo = ESP_RST_UNKNOWN;

void reset_motivo_init(void)
{
    s_motivo = (uint8_t)esp_reset_reason();

    if (s_motivo == ESP_RST_SW) {
        esp_ota_img_states_t estado;
        if (s_rtc_magic == RESET_MAGIC && s_rtc_motivo >= RESET_REJOIN_FALHOU && s_rtc_motivo <= RESET_OTA_ROLLBACK) {
            s_motivo = (uint8_t)s_rtc_motivo;
        } else if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &estado) == ESP_OK &&
                   estado == ESP_OTA_IMG_PENDING_VERIFY) {
            // Primeiro boot de um firmware instalado por uma versão que não guardava o motivo
            s_motivo = RESET_OTA;
        }
    }
    s_rtc_magic = 0; // vale para um boot só
}

uint8_t reset_motivo_get(void)
{
    return s_motivo;
}

void reset_motivo_set(reset_motivo_t motivo)
{
    s_rtc_motivo = motivo;
    s_rtc_magic  = RESET_MAGIC;
}

void reset_motivo_restart(reset_motivo_t motivo)
{
    reset_motivo_set(motivo);
    esp_restart();
}
