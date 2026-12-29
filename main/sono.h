#pragma once

// Mede quanto tempo o chip passa em light sleep, para investigar o consumo sem multímetro.
// Publicado como atributo Zigbee (ver ATTR_SONO_ID e ATTR_SONO_PROFUNDO_ID).

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define SONO_SEM_DADOS 0xFFFF // valor do atributo antes da primeira medição

// Registra a medição. Chamar uma vez, antes de ligar o light sleep.
esp_err_t sono_init(void);

// Começa uma janela de medição nova.
void sono_reinicia(void);

// Se a janela atual já tem pelo menos min_s segundos, devolve true, preenche os resultados em
// centésimos de % do tempo da janela (0 a 10000) e começa outra janela.
//   total:    tempo em light sleep
//   profundo: tempo em light sleep com os periféricos desligados (domínio TOP), o modo econômico
bool sono_mede(uint32_t min_s, uint16_t *total, uint16_t *profundo);
