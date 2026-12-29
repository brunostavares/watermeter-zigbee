// OTA do WaterMeter: contorna um defeito da esp-zigbee-lib 2.0.5 (corrigido na 2.1.1).
// Quando um pedido de bloco chega duplicado, a lib fica com dois pedidos em voo; se um ultrapassa
// o outro, ela perde um bloco e o download trava. Aqui o Z2M ignora repetidos e responde em ordem.
// Só afeta o WaterMeter e só durante um OTA. Para desativar: apague este arquivo e reinicie o Z2M.
import {createRequire} from 'node:module';

const IEEE = '0x0000000000000000'; // TROQUE pelo endereço IEEE do seu WaterMeter (aparece na página do device no Z2M)
const OTA_JS = '/app/node_modules/zigbee-herdsman/dist/controller/helpers/ota.js';
const REPETIDO_MS = 5000; // a retentativa de verdade da lib vem após 10 s e com outro número
const MAX_ADIANTADOS = 4;

export function aplica(OtaSession, agora = () => Date.now()) {
    const original = OtaSession.prototype.sendImageBlockResponse;

    OtaSession.prototype.sendImageBlockResponse = async function (pedido, tsn, pageOffset, pageSize, abort) {
        if (this.ieeeAddr !== IEEE || pageSize || abort) {
            return await original.call(this, pedido, tsn, pageOffset, pageSize, abort);
        }
        const st = (this.wmOta ??= {proximo: 0, enviados: new Map(), repetidos: 0, adiantados: 0});
        const total = this.image.header.totalImageSize;
        const passo = Math.min(this.dataSettings.baseSize, pedido.maximumDataSize ?? 255);
        const envia = async (offset, t) => {
            await original.call(this, {...pedido, fileOffset: offset}, t, 0, 0, false);
            st.enviados.set(offset, {tsn: t, em: agora()});
            st.proximo = Math.max(st.proximo, Math.min(offset + passo, total));
            if (st.enviados.size > 32) st.enviados.delete(st.enviados.keys().next().value);
        };

        const offset = pedido.fileOffset;
        if (offset === 0) st.proximo = 0; // recomeço
        const ja = st.enviados.get(offset);
        if (ja && ja.tsn === tsn && agora() - ja.em < REPETIDO_MS) {
            st.repetidos++;
            return pageOffset;
        }
        // Pedido adiantado: manda antes os blocos que faltam (os pedidos deles estão atrasados)
        const faltam = offset > st.proximo ? Math.ceil((offset - st.proximo) / passo) : 0;
        if (faltam > 0 && faltam <= MAX_ADIANTADOS) {
            for (let i = faltam; i > 0; i--) {
                st.adiantados++;
                await envia(offset - i * passo, (tsn - i) & 0xff);
            }
        }
        await envia(offset, tsn);
        return pageOffset;
    };
    return () => {
        OtaSession.prototype.sendImageBlockResponse = original;
    };
}

export default class WatermeterOta {
    constructor(zigbee, mqtt, state, publishEntityState, eventBus, enableDisableExtension, restartCallback, addExtension, settings, logger) {
        this.logger = logger;
    }

    async start() {
        const {OtaSession} = createRequire(import.meta.url)(OTA_JS);
        this.desfaz = aplica(OtaSession);
        this.logger?.info('watermeter_ota: correção do OTA ativa');
    }

    async stop() {
        this.desfaz?.();
    }
}
