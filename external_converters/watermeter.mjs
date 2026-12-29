import {presets, access} from 'zigbee-herdsman-converters/lib/exposes';
import * as reporting from 'zigbee-herdsman-converters/lib/reporting';

// Atributo do fabricante com a tensão da bateria em mV (firmware: ATTR_BATTERY_MV_ID)
const ATTR_BATTERY_MV = 0xF000;
const WATERMETER_MANUF_CODE = 0x131B;

// Motivo do último reset (firmware: ATTR_RESET_MOTIVO_ID e main/reset_motivo.h)
const ATTR_RESET_MOTIVO = 0xF001;
const RESET_MOTIVOS = {
    0: 'desconhecido',
    1: 'energia_ligada',
    2: 'pino_externo',
    3: 'software',
    4: 'erro_fatal',
    5: 'watchdog_interrupcao',
    6: 'watchdog_tarefa',
    7: 'watchdog_outro',
    8: 'deep_sleep',
    9: 'queda_de_tensao',
    10: 'sdio',
    11: 'usb',
    12: 'jtag',
    13: 'erro_efuse',
    14: 'falha_na_alimentacao',
    15: 'cpu_travada',
    128: 'rejoin_falhou',
    129: 'sem_resposta_da_rede',
    130: 'zigbee_recusou_rejoin',
    131: 'sem_memoria',
    132: 'atualizacao_ota',
    133: 'ota_desfeita',
};

// Tempo em light sleep, em centésimos de % (firmware: ATTR_SONO_ID e ATTR_SONO_PROFUNDO_ID)
const ATTR_SONO = 0xF002;
const ATTR_SONO_PROFUNDO = 0xF003;
const SONO_SEM_DADOS = 0xFFFF;

function parseU48(value) {
    if (Array.isArray(value)) {
        const low = Number(value[0]) >>> 0;
        const high = Number(value[1]) >>> 0;
        return low + high * 4294967296;
    }
    return Number(value);
}

const fzLocal = {
    water_metering: {
        cluster: 'seMetering',
        type: ['attributeReport', 'readResponse'],
        convert: (model, msg, publish, options, meta) => {
            const result = {};
            const factor = 0.001; // 1 / 1000

            if (msg.data.currentSummDelivered !== undefined) {
                const rawLiters = parseU48(msg.data.currentSummDelivered);
                result.water_consumed = Number((rawLiters * factor).toFixed(3)); // m³
                result.water_consumed_liters = rawLiters;                        // L
            }
            if (msg.data.hoursInOperation !== undefined) {
                result.hours_in_operation = msg.data.hoursInOperation;
            }
            const motivo = msg.data[ATTR_RESET_MOTIVO] ?? msg.data[String(ATTR_RESET_MOTIVO)];
            if (motivo !== undefined) {
                result.reset_reason = RESET_MOTIVOS[Number(motivo)] ?? 'desconhecido';
            }
            for (const [id, nome] of [[ATTR_SONO, 'sleep_time'], [ATTR_SONO_PROFUNDO, 'eco_sleep_time']]) {
                const valor = msg.data[id] ?? msg.data[String(id)];
                if (valor !== undefined && Number(valor) !== SONO_SEM_DADOS) {
                    result[nome] = Number(valor) / 100; // %
                }
            }
            return result;
        },
    },
    battery: {
        cluster: 'genPowerCfg',
        type: ['attributeReport', 'readResponse'],
        convert: (model, msg, publish, options, meta) => {
            const result = {};

            if (msg.data.batteryPercentageRemaining !== undefined) {
                result.battery = msg.data.batteryPercentageRemaining;
                result.battery_low = msg.data.batteryPercentageRemaining < 10;
            }

            // Tensão em mV: atributo do fabricante 0xF000 (manuf 0x131B), resolução de 10 mV.
            // (O BatteryVoltage padrão, em passos de 100 mV, não existe mais no firmware.)
            const mv = msg.data[ATTR_BATTERY_MV] ?? msg.data[String(ATTR_BATTERY_MV)];
            if (mv !== undefined) {
                result.voltage = Number(mv); // em mV
            }

            return result;
        },
    },
};

export default {
    zigbeeModel: ['WaterMeter'],
    model: 'WaterMeter',
    vendor: 'TavaresLAB',
    description: 'WaterMeter criado em ESP32C6 com detecção por sensor CNY70',
    fromZigbee: [fzLocal.water_metering, fzLocal.battery],
    toZigbee: [],
    ota: true, // firmware pela rede Zigbee (exige firmware com o cluster OTA)
    exposes: [
        presets.numeric('water_consumed', access.STATE)
            .withUnit('m³')
            .withDescription('Consumo total'),
        presets.numeric('water_consumed_liters', access.STATE)
            .withUnit('L')
            .withDescription('Consumo total (L)'),
        presets.numeric('hours_in_operation', access.STATE)
            .withUnit('h')
            .withDescription('Horas em operação'),
        presets.enum('reset_reason', access.STATE, Object.values(RESET_MOTIVOS))
            .withDescription('Motivo do último reset'),
        presets.numeric('sleep_time', access.STATE)
            .withUnit('%')
            .withDescription('Tempo dormindo (light sleep)'),
        presets.numeric('eco_sleep_time', access.STATE)
            .withUnit('%')
            .withDescription('Tempo dormindo com os periféricos desligados (modo econômico)'),
        presets.battery(),
        presets.battery_low(),
        presets.battery_voltage(),
    ],

    configure: async (device, coordinatorEndpoint) => {
        const endpoint = device.getEndpoint(1);
        console.log('Iniciando configure');
        if (!endpoint) return;
        await reporting.bind(endpoint, coordinatorEndpoint, ['seMetering', 'genPowerCfg']);
        await reporting.currentSummDelivered(endpoint, {
            min: 10,     // Tempo mínimo em segundos entre relatórios
            max: 21600,  // Tempo máximo em segundos (6 h)
            change: 1    // Variação mínima para disparar antes do tempo máximo
        });
        await endpoint.configureReporting('seMetering', [{
            attribute: 'hoursInOperation', // Ou usando o objeto explicitamente: { ID: 0x0202, type: 0x21 }
            minimumReportInterval: 10,
            maximumReportInterval: 21600, // 6 h
            reportableChange: 1
        }]);
        try {
            await endpoint.configureReporting('genPowerCfg', [{
            attribute: 'batteryPercentageRemaining',
            minimumReportInterval: 10,
            maximumReportInterval: 21600, // 6 h
            reportableChange: 1, // 1% de variação
        }]);
            } catch (e) {
            console.log('Reporting de porcentagem de bateria não suportado ou falhou:', e.message);
        }
        try {
            // Tensão da bateria em mV (atributo do fabricante 0xF000, uint16).
            // reportableChange 9: a stack só reporta variação MAIOR que o valor configurado;
            // como o firmware arredonda para 10 mV, 9 faz reportar a cada passo de 10 mV.
            await endpoint.configureReporting('genPowerCfg', [{
            attribute: {ID: ATTR_BATTERY_MV, type: 0x21},
            minimumReportInterval: 10,
            maximumReportInterval: 21600, // 6 h
            reportableChange: 9,
        }], {manufacturerCode: WATERMETER_MANUF_CODE});
            } catch (e) {
            console.log('Reporting da tensão da bateria em mV falhou:', e.message);
        }

        try {
            // Motivo do último reset (enum8 do fabricante): reporta quando muda
            await endpoint.configureReporting('seMetering', [{
            attribute: {ID: ATTR_RESET_MOTIVO, type: 0x30},
            minimumReportInterval: 10,
            maximumReportInterval: 21600, // 6 h
            reportableChange: 0,
        }], {manufacturerCode: WATERMETER_MANUF_CODE});
            await endpoint.read('seMetering', [ATTR_RESET_MOTIVO], {manufacturerCode: WATERMETER_MANUF_CODE});
            } catch (e) {
            console.log('Motivo do reset não suportado ou falhou:', e.message);
        }

        try {
            // Tempo em light sleep (uint16 do fabricante). Só existe a partir da versão 3.
            await endpoint.configureReporting('seMetering', [ATTR_SONO, ATTR_SONO_PROFUNDO].map((ID) => ({
                attribute: {ID, type: 0x21},
                minimumReportInterval: 10,
                maximumReportInterval: 21600, // 6 h
                reportableChange: 9, // reporta a partir de 0,1%
            })), {manufacturerCode: WATERMETER_MANUF_CODE});
        } catch (e) {
            console.log('Tempo de sono não suportado ou falhou:', e.message);
        }

        try {
            await reporting.readMeteringMultiplierDivisor(endpoint);
        } catch (e) {
        console.log('Bind do coordenador falhou: ', e.message);
        }

        try {
            await endpoint.read('seMetering', ['currentSummDelivered','hoursInOperation']);
        } catch (e) {
        console.log('Read do atributo falhou: ', e.message);
        }
    },
};