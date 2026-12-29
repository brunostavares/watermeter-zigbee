#!/usr/bin/env python3
"""Gera o diagrama elétrico do WaterMeter (PDF, PNG e SVG).

Uso: pip install schemdraw matplotlib && python3 gera_diagrama.py
Tracejado laranja = ligação ainda não confirmada na montagem.
"""
import schemdraw
import schemdraw.elements as elm

Q = '#c2410c'  # a confirmar
D = schemdraw.Drawing(show=False)
D.config(unit=2.5, fontsize=12, lw=1.6, font='DejaVu Sans')


def fio(*pts, **kw):
    for a, b in zip(pts, pts[1:]):
        e = elm.Line().at(a).to(b)
        if kw:
            e = e.color(kw['color']).linestyle('--')
        D.add(e)


def ponto(p):
    D.add(elm.Dot().at(p))


def txt(p, s, tam=11, cor='black', al='left'):
    D.add(elm.Label().at(p).label(s, fontsize=tam, color=cor, halign=al, valign='center', loc='center'))


def caixa(a, b, cor='black', ls='-'):
    D.add(elm.Rect(corner1=(0, 0), corner2=(b[0] - a[0], b[1] - a[1])).at(a).theta(0).color(cor).linestyle(ls))


def gnd(p):
    D.add(elm.Ground().at(p))


def v33(p):
    D.add(elm.Vdd().at(p).label('+3V3', fontsize=11))


# ---- Alimentação
txt((0, 15.2), 'ALIMENTAÇÃO', 14)
fio((1, 12), (9.5, 12))
for x, n in ((1, 'BT1'), (3.6, 'BT2')):
    fio((x, 12), (x, 9.2))
    D.add(elm.BatteryCell().at((x, 9.2)).to((x, 6.7)))
    fio((x, 6.7), (x, 4))
    txt((x + .55, 7.95), f'{n}\n18650\n2450 mAh', 10)
    txt((x - .4, 8.5), '+', 13, al='center')
    gnd((x, 4))
ponto((3.6, 12))
txt((2.3, 12.4), '+BAT (máx. 4,2 V)', 11)
ponto((7, 12))
D.add(elm.ResistorIEC().at((7, 12)).to((7, 8.6)))
D.add(elm.ResistorIEC().at((7, 8)).to((7, 4.6)))
fio((7, 8.6), (7, 8)); fio((7, 4.6), (7, 4)); gnd((7, 4))
txt((7.5, 10.3), 'R1\n100 kΩ'); txt((7.5, 6.3), 'R2\n100 kΩ')
ponto((7, 8.3)); fio((7, 8.3), (8.6, 8.3)); txt((8.7, 8.3), 'VBAT_SENSE', 11)

caixa((9.9, 9.2), (14.1, 13))
txt((12, 14), 'U1 · módulo TPS63070', 12, al='center')
txt((12, 13.45), 'buck-boost, saída 3,3 V', 10, al='center')
fio((9.5, 12), (9.9, 12)); txt((10.05, 12), 'VIN')
txt((13.95, 12), 'VOUT', al='right'); txt((13.95, 10.2), 'PS/SYNC', al='right')
txt((12, 9.5), 'GND', al='center')
fio((12, 9.2), (12, 4)); gnd((12, 4))
fio((14.1, 10.2), (14.6, 10.2)); txt((14.7, 10.2), 'nível\nalto', 10)

# ---- Entrada no XIAO: não confirmada
fio((14.1, 12), (15.4, 12)); txt((14.2, 12.4), '3,3 V', 10)
D.add(elm.Line().at((15.4, 12)).to((16.2, 12)).color(Q).linestyle('--'))
caixa((16.2, 11.6), (17, 12.4), Q); txt((16.6, 12), '?', 14, Q, 'center')
fio((17, 12), (18.2, 12), color=Q)
fio((17.6, 12), (17.6, 10), color=Q)
fio((17.6, 11), (18.2, 11), color=Q); fio((17.6, 10), (18.2, 10), color=Q)
txt((16.4, 13.1), 'A CONFIRMAR 1:\nvai a só um destes pinos', 10, Q, 'center')

# ---- XIAO
caixa((19, 3.2), (24.6, 13))
txt((21.8, 14), 'U2 · Seeed XIAO ESP32-C6', 12, al='center')
for y, n in ((12, '5V'), (11, 'BAT+'), (10, '3V3'), (7.6, 'D2 / GPIO2'), (4.6, 'GND')):
    fio((18.2, y), (19, y)); txt((19.15, y), n)
fio((17.9, 7.6), (18.2, 7.6)); txt((17.7, 7.65), 'VBAT_SENSE', 11, al='right')
fio((18.2, 4.6), (18.2, 4)); gnd((18.2, 4))
for y, n in ((9.9, 'D0 / GPIO0'), (3.7, 'D1 / GPIO1')):
    fio((24.6, y), (25.4, y)); txt((24.45, y), n, al='right')
txt((24.45, 12), 'U.FL', al='right')
fio((24.6, 12), (25.6, 12), (25.6, 12.4)); D.add(elm.Antenna().at((25.6, 12.4)))
txt((25.9, 12), 'ANT1 externa', 10)
txt((21.9, 6.1), 'interno: GPIO3 = 0,\nGPIO14 = 1 (antena externa)', 9, al='center')

# ---- Sensor
txt((28.2, 15.2), 'SENSOR ÓPTICO', 14)
caixa((28.2, 4.9), (35, 9.4), ls='--')
txt((31.5, 9.05), 'U3 · CNY70', 12, al='center')
v33((29.8, 13.4)); D.add(elm.ResistorIEC().at((29.8, 13.4)).to((29.8, 10.4)))
txt((30.3, 11.9), 'R4\n10 kΩ')
fio((29.8, 10.4), (29.8, 8)); ponto((29.8, 9.9)); fio((29.8, 9.9), (25.4, 9.9))
txt((25.6, 10.25), 'CNY70_OUT', 10)
T = D.add(elm.NpnPhoto().theta(0).anchor('collector').at((29.8, 8)))
e = T.absanchors['emitter']
fio((e[0], e[1]), (e[0], 4.5)); gnd((e[0], 4.5))
txt((30, 8.3), 'C'); txt((30, 6.3), 'E')
v33((33, 13.4)); D.add(elm.ResistorIEC().at((33, 13.4)).to((33, 10.4)))
txt((33.5, 11.9), 'R3\n220 Ω')
fio((33, 10.4), (33, 8.3)); D.add(elm.LED().at((33, 8.3)).to((33, 5.8)))
fio((33, 5.8), (33, 3.7), (25.4, 3.7)); txt((33.2, 8.3), 'A'); txt((33.2, 5.9), 'K')
txt((25.6, 4.05), 'LED_IR (0 = aceso)', 10)

# ---- Rodapé
fio((0, 2.6), (35.4, 2.6))
txt((0, 1.1), 'Funcionamento\n'
    '• Todos os GND são o mesmo ponto; +3V3 é a linha de 3,3 V do circuito.\n'
    '• VBAT_SENSE = tensão da bateria ÷ 2 (o firmware multiplica por 2).\n'
    '• Volta contada quando o ADC de D0 cai abaixo de 300 (rearma acima de 1000).', 10)
txt((14.2, 1.1), 'A confirmar na montagem\n'
    '1. Pino do XIAO que recebe os 3,3 V do TPS63070.\n'
    '2. Capacitores, chave liga/desliga, proteção e carregador: não informados.\n'
    '3. Pino EN do TPS63070 (não desenhado). 4. R1 e R2: dois resistores de 100 kΩ?', 10, Q)
txt((27.6, 1.1), 'WaterMeter Zigbee: diagrama elétrico\n'
    'Rev. A (preliminar) · 2026-12-29\n'
    'Pinos conforme firmware v3 (main/watermeter.c)\n'
    'CNY70: letras de função, não números de pino', 10)

for ext in ('pdf', 'svg', 'png'):
    D.save(f'diagrama-eletrico.{ext}', dpi=130, transparent=False)
