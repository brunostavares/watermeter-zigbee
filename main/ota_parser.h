#pragma once

// Leitor em fluxo do arquivo OTA do Zigbee (cabeçalho + elemento "Upgrade Image", tag 0x0000).
// C puro, sem dependências do ESP-IDF, para poder ser testado no computador.

#include <stdbool.h>
#include <stdint.h>

typedef int (*ota_parser_write_t)(void *ctx, const uint8_t *data, uint32_t len); // 0 = OK

typedef struct {
    uint32_t total;       // tamanho total do arquivo OTA (informado pelo servidor)
    uint32_t offset;      // bytes já consumidos do arquivo = próximo offset esperado
    uint16_t hdr_len;     // tamanho do cabeçalho (campo do próprio arquivo)
    uint8_t  buf[8];      // montagem de campos que podem vir partidos entre blocos
    uint8_t  buf_len;
    uint16_t tag;         // elemento atual
    uint32_t tag_left;    // bytes que faltam do elemento atual
    bool     in_element;
    uint32_t image_size;  // tamanho do firmware (0 = elemento ainda não encontrado)
    uint32_t image_done;  // bytes de firmware já entregues
    uint32_t max_image;   // tamanho máximo aceito (partição de destino)
} ota_parser_t;

typedef enum {
    OTA_PARSER_OK = 0,
    OTA_PARSER_ERR_GAP,       // faltou um bloco no meio
    OTA_PARSER_ERR_FORMAT,    // não é um arquivo OTA válido
    OTA_PARSER_ERR_TOO_BIG,   // firmware não cabe na partição
    OTA_PARSER_ERR_WRITE,     // falha ao gravar
} ota_parser_err_t;

void ota_parser_init(ota_parser_t *p, uint32_t total, uint32_t max_image);
ota_parser_err_t ota_parser_feed(ota_parser_t *p, uint32_t file_offset, const uint8_t *data, uint32_t len,
                                 ota_parser_write_t write, void *ctx);
bool ota_parser_complete(const ota_parser_t *p);
