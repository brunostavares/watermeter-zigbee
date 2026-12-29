#pragma once

// Motivo do último reset, publicado como atributo Zigbee (ver ATTR_RESET_MOTIVO_ID).

#include <stdint.h>

// 0 a 15: valores do esp_reset_reason_t (informados pelo chip).
// 0x80 em diante: reinícios pedidos pelo próprio firmware (o chip só informaria "software").
// A tradução para texto fica no conversor do Zigbee2MQTT: mude os dois juntos.
typedef enum {
    RESET_REJOIN_FALHOU       = 0x80, // rejoin antecipado não resolveu em 15 min
    RESET_SEM_RESPOSTA        = 0x81, // watchdog: 4h10 sem resposta do coordenador
    RESET_COMMISSIONING       = 0x82, // a stack Zigbee recusou o commissioning
    RESET_SEM_MEMORIA         = 0x83, // não conseguiu agendar o retry do rejoin
    RESET_OTA                 = 0x84, // firmware novo instalado via OTA
    RESET_OTA_ROLLBACK        = 0x85, // firmware novo não entrou na rede: voltou ao anterior
} reset_motivo_t;

// Lê o motivo do último reset. Chamar uma vez, no início do app_main.
void reset_motivo_init(void);

// Motivo do último reset.
uint8_t reset_motivo_get(void);

// Guarda o motivo para o próximo boot (sobrevive a reset, não a falta de energia).
void reset_motivo_set(reset_motivo_t motivo);

// Guarda o motivo e reinicia.
void reset_motivo_restart(reset_motivo_t motivo) __attribute__((noreturn));
