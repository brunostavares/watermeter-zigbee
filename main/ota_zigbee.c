#include "ota_zigbee.h"

#include "esp_check.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#ifdef CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif

#include "esp_zigbee.h"
#include "ezbee/nwk.h"
#include "ezbee/zcl/cluster/ota_upgrade.h"

#include "ota_parser.h"
#include "reset_motivo.h"
#include "watermeter.h"

static const char *TAG = "OTA";

// Bloco de 64 bytes: cabe em um pacote Zigbee sem fragmentação. O Z2M manda 50 por padrão;
// para usar 64, peça default_maximum_data_size: 64 na atualização (ver README).
#define OTA_BLOCO_BYTES          64
#define OTA_BLOCO_RETENTATIVAS   10
#define OTA_BLOCO_TIMEOUT_MS     10000

// Durante o download o device consulta o parent rapidamente. Em repouso ele só consulta a
// cada keep_alive (7 s, ver ZED_KEEP_ALIVE_MS), o que faria cada bloco levar até 7 s.
#define OTA_POLL_RAPIDO_MS       100
#define OTA_KEEPALIVE_MS         500

#define OTA_PARADO_S             (5 * 60)   // sem blocos por 5 min => desiste
#define OTA_CONFIRMA_S           (30 * 60)  // firmware novo sem rede por 30 min => volta ao anterior
#define OTA_ESTAVEL_S            (10 * 60)  // na rede por 10 min sem reiniciar => confirma o firmware novo

static volatile bool          s_ativo = false;
static volatile uint32_t      s_ultimo_bloco_s = 0;
static volatile bool          s_aguarda_confirmacao = false;
static volatile uint32_t      s_rede_ok_s = 0; // quando o firmware novo entrou na rede (0 = ainda não)
static const esp_partition_t *s_particao = NULL;
static esp_ota_handle_t       s_handle = 0;
static bool                   s_handle_aberto = false;
static ota_parser_t           s_parser;
static uint32_t               s_keepalive_normal_ms = 0;
static uint32_t               s_fast_poll_normal_ms = 0;
static uint8_t                s_ultimo_pct = 0;
#ifdef CONFIG_PM_ENABLE
static esp_pm_lock_handle_t   s_sem_sleep = NULL;
#endif

static uint32_t agora_s(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000000LL);
}

// ---------- Modo rápido do rádio (contexto da stack ou com o lock do Zigbee) ----------

static void radio_rapido(void)
{
    s_keepalive_normal_ms = ezb_nwk_get_keepalive_interval();
    s_fast_poll_normal_ms = ezb_nwk_get_fast_poll_interval();
    ezb_nwk_set_fast_poll_interval(OTA_POLL_RAPIDO_MS);
    ezb_nwk_set_keepalive_interval(OTA_KEEPALIVE_MS);
#ifdef CONFIG_PM_ENABLE
    if (s_sem_sleep == NULL) {
        esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "ota", &s_sem_sleep);
    }
    if (s_sem_sleep != NULL) {
        esp_pm_lock_acquire(s_sem_sleep);
    }
#endif
}

static void radio_normal(void)
{
    ezb_nwk_set_keepalive_interval(s_keepalive_normal_ms);
    ezb_nwk_set_fast_poll_interval(s_fast_poll_normal_ms);
#ifdef CONFIG_PM_ENABLE
    if (s_sem_sleep != NULL) {
        esp_pm_lock_release(s_sem_sleep);
    }
#endif
}

// Encerra o download (sucesso ou erro) e libera tudo. Pode ser chamada mais de uma vez.
static void ota_encerra(void)
{
    if (s_handle_aberto) {
        esp_ota_abort(s_handle);
        s_handle_aberto = false;
    }
    if (s_ativo) {
        s_ativo = false;
        radio_normal();
    }
}

// ---------- Etapas do download ----------

static int grava_firmware(void *ctx, const uint8_t *data, uint32_t len)
{
    esp_err_t ret = esp_ota_write(s_handle, data, len);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Falha ao gravar: %s", esp_err_to_name(ret));
    }
    return ret == ESP_OK ? 0 : -1;
}

static esp_err_t ota_inicio(const ezb_zcl_ota_upgrade_client_progress_start_t *start)
{
    ota_encerra(); // limpa um download anterior que tenha ficado pela metade

    ESP_LOGI(TAG, "Início: versão 0x%08lx, %lu bytes", (unsigned long)start->file_version,
             (unsigned long)start->image_size);

    s_particao = esp_ota_get_next_update_partition(NULL);
    ESP_RETURN_ON_FALSE(s_particao, ESP_ERR_NOT_FOUND, TAG, "Sem partição OTA");

    // SEQUENTIAL_WRITES apaga setor a setor: apagar a partição inteira de uma vez
    // travaria a stack Zigbee por vários segundos.
    ESP_RETURN_ON_ERROR(esp_ota_begin(s_particao, OTA_WITH_SEQUENTIAL_WRITES, &s_handle), TAG,
                        "esp_ota_begin falhou");
    s_handle_aberto = true;

    ota_parser_init(&s_parser, start->image_size, s_particao->size);
    s_ultimo_pct     = 0;
    s_ultimo_bloco_s = agora_s();
    s_ativo          = true;
    radio_rapido();
    return ESP_OK;
}

static esp_err_t ota_bloco(const ezb_zcl_ota_upgrade_client_progress_receiving_t *rx)
{
    ESP_RETURN_ON_FALSE(s_handle_aberto, ESP_ERR_INVALID_STATE, TAG, "Bloco sem download aberto");

    ota_parser_err_t err = ota_parser_feed(&s_parser, rx->file_offset, rx->block, rx->block_size, grava_firmware, NULL);
    ESP_RETURN_ON_FALSE(err == OTA_PARSER_OK, ESP_FAIL, TAG, "Bloco inválido (erro %d, offset %lu, esperado %lu)", err,
                        (unsigned long)rx->file_offset, (unsigned long)s_parser.offset);

    s_ultimo_bloco_s = agora_s();
    uint8_t pct = (uint8_t)((uint64_t)s_parser.offset * 100 / s_parser.total);
    if (pct != s_ultimo_pct) {
        s_ultimo_pct = pct;
        ESP_LOGI(TAG, "%u%%", pct);
    }
    return ESP_OK;
}

// Fim do download: confere o arquivo e o SHA-256 do firmware antes de dizer ao Z2M que deu certo.
static esp_err_t ota_confere(void)
{
    ESP_RETURN_ON_FALSE(s_handle_aberto && ota_parser_complete(&s_parser), ESP_FAIL, TAG, "Arquivo incompleto");
    s_handle_aberto = false; // esp_ota_end libera o handle mesmo quando falha
    return esp_ota_end(s_handle);
}

static void ota_progresso(ezb_zcl_ota_upgrade_client_progress_message_t *msg)
{
    esp_err_t ret = ESP_OK;

    switch (msg->in.progress) {
    case EZB_ZCL_OTA_UPGRADE_PROGRESS_START:
        ret = ota_inicio(&msg->in.start);
        break;
    case EZB_ZCL_OTA_UPGRADE_PROGRESS_RECEIVING:
        ret = ota_bloco(&msg->in.receiving);
        break;
    case EZB_ZCL_OTA_UPGRADE_PROGRESS_CHECK:
        ret = ota_confere();
        ESP_LOGI(TAG, "Verificação: %s", esp_err_to_name(ret));
        s_ultimo_bloco_s = agora_s();
        break;
    case EZB_ZCL_OTA_UPGRADE_PROGRESS_APPLY:
        ret = esp_ota_set_boot_partition(s_particao);
        ESP_LOGI(TAG, "Ativação: %s", esp_err_to_name(ret));
        break;
    case EZB_ZCL_OTA_UPGRADE_PROGRESS_FINISH:
        // O total de litros já está na NVS (é gravado a cada volta)
        ESP_LOGW(TAG, "Concluído: reiniciando no firmware novo");
        reset_motivo_restart(RESET_OTA);
        break;
    case EZB_ZCL_OTA_UPGRADE_PROGRESS_ABORT:
        ESP_LOGW(TAG, "Download cancelado");
        ota_encerra();
        break;
    default:
        break;
    }

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Falha na etapa %d: %s", msg->in.progress, esp_err_to_name(ret));
        ota_encerra();
    }
    msg->out.result = ret == ESP_OK ? EZB_ZCL_STATUS_SUCCESS : EZB_ZCL_STATUS_ABORT;
}

bool ota_zigbee_action_handler(ezb_zcl_core_action_callback_id_t callback_id, void *message)
{
    switch (callback_id) {
    case EZB_ZCL_CORE_OTA_UPGRADE_CLIENT_PROGRESS_CB_ID:
        ota_progresso(message);
        return true;
    case EZB_ZCL_CORE_OTA_UPGRADE_QUERY_NEXT_IMAGE_RSP_CB_ID: {
        ezb_zcl_ota_upgrade_query_next_image_rsp_message_t *rsp = message;
        ESP_LOGI(TAG, "Consulta de versão: status 0x%02x", rsp->in.image.status);
        rsp->out.result = EZB_ZCL_STATUS_SUCCESS;
        return true;
    }
    default:
        return false;
    }
}

// ---------- Criação do cluster ----------

esp_err_t ota_zigbee_add_cluster(ezb_af_ep_desc_t ep_desc)
{
    ezb_zcl_ota_upgrade_cluster_client_config_t cfg = {
        .upgrade_server_id    = EZB_ZCL_OTA_UPGRADE_UPGRADE_SERVER_ID_DEFAULT_VALUE,
        .file_offset          = 0,
        .image_upgrade_status = EZB_ZCL_OTA_UPGRADE_IMAGE_UPGRADE_STATUS_DEFAULT_VALUE,
        .manufacturer_id      = WATERMETER_MANUF_CODE,
        .image_type_id        = WATERMETER_OTA_IMAGE_TYPE,
    };
    uint32_t versao = WATERMETER_FW_VERSION;

    ezb_zcl_cluster_desc_t desc = ezb_zcl_ota_upgrade_create_cluster_desc(&cfg, EZB_ZCL_CLUSTER_CLIENT);
    ESP_RETURN_ON_FALSE(desc != EZB_INVALID_ZCL_CLUSTER_DESC, ESP_FAIL, TAG, "Falha ao criar o cluster OTA");
    ESP_RETURN_ON_FALSE(ezb_zcl_ota_upgrade_cluster_desc_add_attr(desc, EZB_ZCL_ATTR_OTA_UPGRADE_CURRENT_FILE_VERSION_ID,
                                                                  &versao) == EZB_ERR_NONE,
                        ESP_FAIL, TAG, "Falha ao definir a versão");
    ESP_RETURN_ON_FALSE(ezb_af_endpoint_add_cluster_desc(ep_desc, desc) == EZB_ERR_NONE, ESP_FAIL, TAG,
                        "Falha ao adicionar o cluster OTA");
    return ESP_OK;
}

void ota_zigbee_setup(uint8_t ep_id)
{
    ESP_LOGI(TAG, "Firmware 0x%08lx", (unsigned long)WATERMETER_FW_VERSION);

    // Primeiro boot depois de um OTA: o firmware só é confirmado depois de 10 min na rede.
    // Se reiniciar antes disso, o bootloader volta sozinho ao anterior.
    esp_ota_img_states_t estado;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &estado) == ESP_OK &&
        estado == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGW(TAG, "Firmware novo aguardando confirmação");
        s_aguarda_confirmacao = true;
    }

    if (ezb_zcl_ota_upgrade_set_download_block_size(ep_id, OTA_BLOCO_BYTES) != EZB_ERR_NONE ||
        ezb_zcl_ota_upgrade_set_download_retry(ep_id, OTA_BLOCO_RETENTATIVAS, OTA_BLOCO_TIMEOUT_MS) != EZB_ERR_NONE) {
        ESP_LOGW(TAG, "Não foi possível ajustar o bloco/retentativas: usando os padrões da stack");
    }
}

// ---------- Vigilância ----------

bool ota_zigbee_active(void)
{
    return s_ativo;
}

void ota_zigbee_on_network_ready(void)
{
    // Entrar na rede não basta: a confirmação sai em ota_zigbee_tick, depois de OTA_ESTAVEL_S.
    // Assim, um firmware que trava ao dormir reinicia antes disso e o bootloader o desfaz.
    if (s_aguarda_confirmacao && s_rede_ok_s == 0) {
        uint32_t agora = agora_s();
        s_rede_ok_s = agora ? agora : 1;
    }
}

void ota_zigbee_tick(void)
{
    if (s_ativo && (agora_s() - s_ultimo_bloco_s) >= OTA_PARADO_S) {
        esp_zigbee_lock_acquire(portMAX_DELAY);
        if (s_ativo && (agora_s() - s_ultimo_bloco_s) >= OTA_PARADO_S) {
            ESP_LOGE(TAG, "Download parado: desistindo");
            ota_encerra();
        }
        esp_zigbee_lock_release();
    }

    if (s_aguarda_confirmacao && s_rede_ok_s != 0) {
        if ((agora_s() - s_rede_ok_s) >= OTA_ESTAVEL_S && esp_ota_mark_app_valid_cancel_rollback() == ESP_OK) {
            s_aguarda_confirmacao = false;
            ESP_LOGI(TAG, "Firmware novo confirmado");
        }
    } else if (s_aguarda_confirmacao && agora_s() >= OTA_CONFIRMA_S) {
        ESP_LOGE(TAG, "Firmware novo não entrou na rede: voltando ao anterior");
        reset_motivo_set(RESET_OTA_ROLLBACK);
        esp_ota_mark_app_invalid_rollback_and_reboot();
        // Só chega aqui se não houver firmware anterior válido: segue com o atual
        s_aguarda_confirmacao = false;
    }
}
