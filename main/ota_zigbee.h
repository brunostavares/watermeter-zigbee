#pragma once

// Atualização de firmware (OTA) pela rede Zigbee, servida pelo Zigbee2MQTT.

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "ezbee/af.h"
#include "ezbee/zcl/zcl_core.h"

// Cria o cluster OTA Upgrade (cliente) no endpoint. Chamar antes de registrar o device.
esp_err_t ota_zigbee_add_cluster(ezb_af_ep_desc_t ep_desc);

// Ajusta bloco e retentativas. Chamar depois de registrar o device.
void ota_zigbee_setup(uint8_t ep_id);

// Trata os callbacks ZCL do OTA. Retorna true se o callback era do OTA.
// Contexto: stack Zigbee.
bool ota_zigbee_action_handler(ezb_zcl_core_action_callback_id_t callback_id, void *message);

// true enquanto há um download em andamento.
bool ota_zigbee_active(void);

// Desiste de um download parado e volta o rádio ao modo econômico; também desfaz a
// atualização se o firmware novo não entrar na rede. Chamar periodicamente, SEM o lock do Zigbee.
void ota_zigbee_tick(void);

// O device entrou na rede: confirma o firmware novo (cancela o rollback).
void ota_zigbee_on_network_ready(void);
