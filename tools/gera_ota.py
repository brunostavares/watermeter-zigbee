#!/usr/bin/env python3
"""Gera o arquivo .zigbee (OTA) a partir de build/watermeter.bin.

Uso (na raiz do projeto, depois de `idf.py build`):
    python tools/gera_ota.py

Fabricante, tipo e versão são lidos de main/watermeter.h.
"""
import re
import struct
import sys
from pathlib import Path

RAIZ = Path(__file__).resolve().parent.parent
PARTICAO = 0x1E0000


def define(texto, nome):
    m = re.search(rf"^#define\s+{nome}\s+(0x[0-9A-Fa-f]+|\d+)", texto, re.M)
    if not m:
        sys.exit(f"{nome} não encontrado em main/watermeter.h")
    return int(m.group(1), 0)


header_h = RAIZ / "main" / "watermeter.h"
firmware = RAIZ / "build" / "watermeter.bin"
if not firmware.is_file():
    sys.exit("build/watermeter.bin não existe: rode `idf.py build` antes")
if firmware.stat().st_mtime < header_h.stat().st_mtime:
    sys.exit("main/watermeter.h mudou depois do build: rode `idf.py build` de novo")

texto = header_h.read_text(encoding="utf-8")
fabricante = define(texto, "WATERMETER_MANUF_CODE")
tipo = define(texto, "WATERMETER_OTA_IMAGE_TYPE")
versao = define(texto, "WATERMETER_FW_VERSION")

dados = firmware.read_bytes()
if dados[:1] != b"\xe9":
    sys.exit("build/watermeter.bin não parece um firmware ESP32")
if len(dados) > PARTICAO:
    sys.exit(f"Firmware de {len(dados)} bytes não cabe na partição OTA ({PARTICAO})")

elemento = struct.pack("<HI", 0x0000, len(dados)) + dados
TAM_CABECALHO = 56
cabecalho = struct.pack("<IHHHHHIH32sI", 0x0BEEF11E, 0x0100, TAM_CABECALHO, 0, fabricante, tipo, versao, 2,
                        b"WaterMeter", TAM_CABECALHO + len(elemento))

saida = RAIZ / "build" / f"watermeter-{versao:08X}.zigbee"
saida.write_bytes(cabecalho + elemento)
print(f"{saida} ({saida.stat().st_size} bytes, versão 0x{versao:08X})")
