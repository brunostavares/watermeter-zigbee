#include "ota_parser.h"

#include <string.h>

#define OTA_FILE_MAGIC       0x0BEEF11EUL
#define OTA_HDR_MIN_LEN      56   // cabeçalho sem os campos opcionais
#define OTA_ELEMENT_HDR_LEN  6    // tag (2) + tamanho (4)
#define OTA_TAG_UPGRADE_IMAGE 0x0000

static uint32_t min_u32(uint32_t a, uint32_t b)
{
    return a < b ? a : b;
}

static uint32_t le32(const uint8_t *b)
{
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

void ota_parser_init(ota_parser_t *p, uint32_t total, uint32_t max_image)
{
    memset(p, 0, sizeof(*p));
    p->total     = total;
    p->max_image = max_image;
}

ota_parser_err_t ota_parser_feed(ota_parser_t *p, uint32_t file_offset, const uint8_t *data, uint32_t len,
                                 ota_parser_write_t write, void *ctx)
{
    // A esp-zigbee-lib 2.0.5 pode pular blocos se as respostas chegarem fora de ordem
    // (corrigido só na 2.1.1). Repetido: descarta a parte já lida. Pulado: erro.
    if (file_offset > p->offset) {
        return OTA_PARSER_ERR_GAP;
    }
    uint32_t repetido = p->offset - file_offset;
    if (repetido >= len) {
        return OTA_PARSER_OK;
    }
    data += repetido;
    len  -= repetido;

    if (len > p->total - p->offset) {
        return OTA_PARSER_ERR_FORMAT;
    }

    while (len > 0) {
        uint32_t n;

        if (p->offset < 8) {
            // Início do cabeçalho: magic (4) + versão (2) + tamanho do cabeçalho (2)
            n = min_u32(8 - p->offset, len);
            memcpy(p->buf + p->offset, data, n);
            if (p->offset + n == 8) {
                p->hdr_len = (uint16_t)(p->buf[6] | (p->buf[7] << 8));
                if (le32(p->buf) != OTA_FILE_MAGIC || p->hdr_len < OTA_HDR_MIN_LEN || p->hdr_len >= p->total) {
                    return OTA_PARSER_ERR_FORMAT;
                }
            }
        } else if (p->offset < p->hdr_len) {
            // Resto do cabeçalho: fabricante/tipo/versão já foram conferidos pela stack
            n = min_u32(p->hdr_len - p->offset, len);
        } else if (!p->in_element) {
            // Cabeçalho do elemento
            n = min_u32(OTA_ELEMENT_HDR_LEN - p->buf_len, len);
            memcpy(p->buf + p->buf_len, data, n);
            p->buf_len += n;
            if (p->buf_len == OTA_ELEMENT_HDR_LEN) {
                p->buf_len  = 0;
                p->tag      = (uint16_t)(p->buf[0] | (p->buf[1] << 8));
                p->tag_left = le32(p->buf + 2);
                if (p->tag_left > p->total - (p->offset + n)) {
                    return OTA_PARSER_ERR_FORMAT;
                }
                if (p->tag == OTA_TAG_UPGRADE_IMAGE) {
                    if (p->image_size != 0 || p->tag_left == 0) {
                        return OTA_PARSER_ERR_FORMAT; // só um firmware por arquivo
                    }
                    if (p->tag_left > p->max_image) {
                        return OTA_PARSER_ERR_TOO_BIG;
                    }
                    p->image_size = p->tag_left;
                }
                p->in_element = p->tag_left > 0;
            }
        } else {
            // Conteúdo do elemento (tags desconhecidas são ignoradas)
            n = min_u32(p->tag_left, len);
            if (p->tag == OTA_TAG_UPGRADE_IMAGE) {
                if (write(ctx, data, n) != 0) {
                    return OTA_PARSER_ERR_WRITE;
                }
                p->image_done += n;
            }
            p->tag_left  -= n;
            p->in_element = p->tag_left > 0;
        }

        p->offset += n;
        data      += n;
        len       -= n;
    }
    return OTA_PARSER_OK;
}

bool ota_parser_complete(const ota_parser_t *p)
{
    return p->total > 0 && p->offset == p->total && !p->in_element && p->buf_len == 0 && p->image_size > 0 &&
           p->image_done == p->image_size;
}
