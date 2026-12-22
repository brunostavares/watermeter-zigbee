import {presets, access} from 'zigbee-herdsman-converters/lib/exposes';
import * as reporting from 'zigbee-herdsman-converters/lib/reporting';

// Atributo do fabricante com a tensão da bateria em mV (firmware: ATTR_BATTERY_MV_ID)
const ATTR_BATTERY_MV = 0xF000;
const WATERMETER_MANUF_CODE = 0x131B;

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