/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "PianoMca.h"

#define NO_CYCLE 0xffu
#define ONLINE_UV 4000000    /* a bus above 4 V: a source is attached */
#define HV_MIN_UV 8000000    /* the 9 V request took when the bus settles in 8.0-9.6 V */
#define HV_MAX_UV 9600000
#define HV_LOST_UV 7000000
#define HV_ASK_AFTER 3       /* cycles after attach before 9 V is asked for (stock waits 15 s for the authentication) */
#define HV_CHECKS 3          /* cycles the bus has to reach 9 V in */
#define TRIES 3              /* refused writes of one wanted limit in a row, enable writes per attach */

/* What one cycle reads; pd: only when the source is a PD source. */
static const struct {uint32_t property; uint8_t pd;} kFields[McaFields] = {
    [McaBusVoltage] = {PIANO_MCA_BUS_VOLTAGE, 0},
    [McaBusCurrent] = {PIANO_MCA_BUS_CURRENT, 0},
    [McaType] = {PIANO_MCA_REAL_TYPE, 0},
    [McaIcl] = {PIANO_MCA_ICL, 0},
    [McaTbat] = {PIANO_MCA_TBAT, 0},
    [McaChargeEnable] = {PIANO_MCA_CHARGE_ENABLE, 0},
    [McaStatus] = {PIANO_MCA_STATUS, 0},
    [McaPackVoltage] = {PIANO_MCA_PACK_VOLTAGE, 0},
    [McaPackCurrent] = {PIANO_MCA_PACK_CURRENT, 0},
    [McaInputSuspend] = {PIANO_MCA_INPUT_SUSPEND, 0},
    [McaAiclEnable] = {PIANO_MCA_AICL_ENABLE, 0},
    [McaAiclStatus] = {PIANO_MCA_AICL_STATUS, 0},
    [McaOtgBoost] = {PIANO_MCA_OTG_BOOST, 0},
    [McaOtgGate] = {PIANO_MCA_OTG_GATE, 0},
    [McaTypecMode] = {PIANO_MCA_TYPEC_MODE, 0},
    [McaSnkSrc] = {PIANO_MCA_SNK_SRC, 0},
    [McaUsbType] = {PIANO_MCA_USB_TYPE, 0},
    [McaTermVolt] = {PIANO_MCA_TERM_VOLT, 0},
    [McaCpState] = {PIANO_MCA_CP_STATE, 0},
    [McaOtgCfg] = {PIANO_MCA_OTG_CFG, 0},
    [McaCidCfg] = {PIANO_MCA_CID_CFG, 0},
    [McaOtgPlugin] = {PIANO_MCA_OTG_PLUGIN, 0},
    [McaCcToggle] = {PIANO_MCA_CC_TOGGLE, 0},
    [McaDataRole] = {PIANO_MCA_DATA_ROLE, 0},
    [McaPdState] = {PIANO_MCA_PD_STATE, 0},
    [McaVerify] = {PIANO_MCA_VERIFY, 0},   /* always: a stuck adapter authentication holds the bus at 5 V (Ubuntu #20) */
    [McaPdos] = {PIANO_MCA_PDOS, 1},
    [McaLpd] = {PIANO_MCA_LPD_STATUS, 0},
};

_Static_assert(McaFields <= 32, "PianoMca.valid has one bit per field");

/* piano's OTG configuration (PIANO_MCA_OTG_CFG): the charger boost, the PMIC GPIO controller, no external GPIOs. */
static const uint32_t kOtgConfig[4] = {2u, 1u, 0x709u, 0x70au};

static void put32(uint8_t *p, uint32_t v) {p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);}
static uint32_t le32(const uint8_t *p) {return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;}
static void zero(void *p, uint32_t n) {for (uint32_t i = 0; i < n; ++i) ((uint8_t *)p)[i] = 0;}
static uint32_t min32(uint32_t a, uint32_t b) {return a < b ? a : b;}

static int is_pd(int type) {return type == PIANO_MCA_TYPE_PD || type == PIANO_MCA_TYPE_PD_VERIFY || type == PIANO_MCA_TYPE_PD_PPS;}
/* The properties whose payload is one byte, not four. */
static int one_byte(unsigned field)
{
    return field == McaChargeEnable || field == McaInputSuspend || field == McaAiclEnable || field == McaCpState || field == McaCcToggle;
}

void piano_mca_init(PianoMca *m, unsigned policy, int hv_allowed)
{
    zero(m, sizeof *m);
    m->cursor = NO_CYCLE;
    m->policy = policy ? 1 : 0;
    m->hv_allowed = policy && hv_allowed;
}

static void reset_attach(PianoMca *m)
{
    m->hv = McaHvOff;
    m->hv_checks = m->attach_cycles = 0;
    m->icl_tries = m->fcc_tries = m->enable_tries = m->unsuspend_tries = 0;
    m->icl_want = m->fcc_want = 0;
    m->sdp_backoff = 0;
}

void piano_mca_link(PianoMca *m, int up)
{
    m->cursor = NO_CYCLE;
    m->in_flight = m->refresh_wanted = 0;
    m->queued = m->sent_write = 0;
    m->pan_in_flight = m->pan_pending = m->pan_enabled = 0;
    m->ucsi = 0;
    m->ucsi_version = 0;
    m->ucsi_cci = m->ucsi_ret = m->ucsi_bytes = 0;
    m->valid = 0;
    m->pdos = 0;
    m->settled = 0;
    m->late_pending = 0;   /* an answer from before the link belongs to another generation */
    if (!up) {m->pan_enable = 0; return;}
    m->links++;
    m->icl_set = m->fcc_set = 0;   /* a started firmware is on its defaults */
    m->board_done = m->board_tries = 0;   /* and has to be told the board again */
    m->attached = 0;
    reset_attach(m);
    m->pan_enable = 1;
    if (m->ucsi_allowed) m->ucsi = 1;
    piano_mca_refresh(m);
}

static int wanted(const PianoMca *m, unsigned field)
{
    if (!kFields[field].pd || m->external) return 1;
    return piano_mca_has(m, McaType) && is_pd(m->value[McaType]);
}

static void skip_to_wanted(PianoMca *m)
{
    while (m->cursor < McaFields && !wanted(m, m->cursor)) m->cursor++;
}

void piano_mca_refresh(PianoMca *m)
{
    if (m->cursor != NO_CYCLE) {m->refresh_wanted = 1; return;}
    m->cursor = 0;
    skip_to_wanted(m);
}

static void header(uint8_t *out, uint32_t owner, uint32_t opcode)
{
    put32(out, owner);
    put32(out + 4, PIANO_MCA_TYPE_REQUEST);
    put32(out + 8, opcode);
}

int piano_mca_write_allowed(uint32_t property, uint32_t value, uint8_t bytes)
{
    switch (property) {
    case PIANO_MCA_ICL:
        return bytes == 4 && value >= PIANO_MCA_ICL_FLOOR &&
               value <= (PIANO_MCA_ICL_MAX_5V > PIANO_MCA_ICL_MAX_9V ? PIANO_MCA_ICL_MAX_5V : PIANO_MCA_ICL_MAX_9V);
    case PIANO_MCA_AICL_ENABLE: return bytes == 1 && value == 1;
    case PIANO_MCA_FCC: return bytes == 4 && value >= 100 && value <= PIANO_MCA_FCC_9V;
    case PIANO_MCA_CHARGE_ENABLE: return bytes == 1 && value == 1;
    case PIANO_MCA_INPUT_SUSPEND: return bytes == 1 && value == 0;   /* only ever un-suspended, never suspended */
    case PIANO_MCA_CP_STATE: return bytes == 1 && value == 1;
    case PIANO_MCA_CID_CFG: return bytes == 4 && value == PIANO_MCA_CID_VALUE;
    case PIANO_MCA_OTG_CFG: return bytes == 16 && value == 0;         /* the payload is kOtgConfig, never the caller's */
    case PIANO_MCA_PD_FIXED: return bytes == 4 && (value == 5000 || value == 9000);
    default: return 0;
    }
}

static uint8_t gCpPps, gCpQc;   /* charge/cp-sess: piano_mca_allow_cp */
void piano_mca_allow_cp(int pps, int qc) {gCpPps = (uint8_t)(pps != 0); gCpQc = (uint8_t)(qc != 0);}

int piano_mca_write_allowed_for(const PianoMca *m, uint32_t property, uint32_t value, uint8_t bytes)
{
    if (!m->external) return piano_mca_write_allowed(property, value, bytes);
    switch (property) {
    case PIANO_MCA_ICL:
        return bytes == 4 && value >= PIANO_MCA_ICL_FLOOR &&
               value <= (m->icl_max > PIANO_MCA_ICL_MAX_9V ? m->icl_max : PIANO_MCA_ICL_MAX_9V);
    case PIANO_MCA_CHARGE_ENABLE: return bytes == 1 && (value == 1 || (value == 0 && m->stop_allowed));
    case PIANO_MCA_PD_FIXED: return bytes == 4 && (value == 5000 || (value == 9000 && m->hv_allowed));
    case PIANO_MCA_QC_VOLT: return bytes == 4 && m->qc3_allowed && (value == 5000 || value == 9000);
    case PIANO_MCA_PPS: {
        const uint32_t mv = (value >> 16) * 20, ma = (value & 0xffffu) * 50;
        return bytes == 4 && ((m->pps_allowed && mv == 9000 && ma >= 500 && ma <= 2500) ||
                              (gCpPps && mv >= 5000 && mv <= 11000 && ma >= 1000 && ma <= 6000));
    }
    case PIANO_MCA_QC_PULSE: return bytes == 4 && gCpQc && (value == 0x20u || value == 0x10u);
    case PIANO_MCA_INPUT_SUSPEND: return 0;   /* the built-in policy's opt-in only */
    case PIANO_MCA_FCC:
        if (m->fcc_fast) return bytes == 4 && value >= 100 && value <= PIANO_MCA_FCC_FAST;
        return piano_mca_write_allowed(property, value, bytes);
    case PIANO_MCA_TERM_VOLT: return bytes == 4 && m->fv_hot && (value == PIANO_MCA_FV_DEFAULT || value == PIANO_MCA_FV_HOT);
    default: return piano_mca_write_allowed(property, value, bytes);
    }
}

void piano_mca_allow_mipps(PianoMca *m, PianoMcaAux *aux)
{
    if (aux) zero(aux, sizeof *aux);
    if (m->aux && m->aux->in_flight) m->in_flight = 0;   /* withdrawn mid-request: the answer, if it comes, is ignored */
    m->aux = aux;
}

int piano_mca_aux_allowed(int write, uint32_t property, const uint8_t *data, uint32_t len)
{
    if (write) {
        const uint32_t v = (len == 4 && data) ? le32(data) : 0xffffffffu;
        switch (property) {
        case 0x21002u: case 0x21010u: return len == 4 && v <= 1;         /* VERIFY_PROCESS, PD_VERIFIED */
        case 0x21003u: case 0x21004u: case 0x21005u: return len == 4;    /* commands 1-3 */
        case 0x21006u: case 0x21007u: return len == 16;                  /* command 4 (seed), 5 (challenge) */
        case 0x21008u: case 0x21009u: return len == 4 && v <= 1;         /* commands 6, 7 with their flag */
        default: return 0;                                               /* 0x2100a (command 8) and everything else: never */
        }
    }
    switch (property) {
    case 0x20002u: case 0x21003u: case 0x2100eu: case 0x21012u: return len == 4;   /* VBUS, version, adapter ID, UVDM state */
    case 0x21007u: return len == 16;                                                 /* the adapter's answer */
    default: return 0;
    }
}

int piano_mca_aux_request(PianoMca *m, int write, uint32_t property, const uint8_t *data, uint32_t len)
{
    PianoMcaAux *a = m->aux;
    if (!a) return -1;
    if (a->wanted || a->in_flight || len > 16 || !piano_mca_aux_allowed(write, property, data, len)) {
        a->refused++;
        return -1;
    }
    a->write = write ? 1 : 0;
    a->property = property;
    a->len = (uint8_t)len;
    zero(a->data, sizeof a->data);
    if (write && data) for (uint32_t i = 0; i < len; i++) a->data[i] = data[i];
    a->done = 0;
    a->wanted = 1;
    return 0;
}

int piano_mca_aux_take(PianoMca *m, int32_t *retcode, uint8_t *data, uint32_t *len)
{
    PianoMcaAux *a = m->aux;
    if (!a || !a->done) return 0;
    a->done = 0;
    if (retcode) *retcode = a->result;
    if (len) *len = a->reply_len;
    if (data) for (uint32_t i = 0; i < a->reply_len; i++) data[i] = a->reply[i];
    return 1;
}

uint32_t piano_mca_next(PianoMca *m, uint8_t out[PIANO_MCA_REQUEST_BYTES])
{
    if (m->in_flight) return 0;
    if (m->aux && m->aux->wanted) {
        PianoMcaAux *a = m->aux;
        zero(out, PIANO_MCA_REQUEST_BYTES);
        header(out, PIANO_MCA_OWNER, a->write ? PIANO_MCA_OP_WRITE : PIANO_MCA_OP_READ);
        put32(out + 12, a->property);
        put32(out + 16, ++m->seq);
        if (a->write) for (unsigned i = 0; i < a->len; i++) out[20 + i] = a->data[i];
        m->sent_property = a->property;
        m->sent_opcode = a->write ? PIANO_MCA_OP_WRITE : PIANO_MCA_OP_READ;
        m->in_flight = 1;
        a->in_flight = 1;
        a->wanted = 0;
        a->sent++;
        return PIANO_MCA_REQUEST_BYTES;
    }
    /* Writes go between cycles, so a cycle's readings belong to one setting. */
    while (m->queued && m->cursor == NO_CYCLE) {
        const uint32_t property = m->queue[0].property, value = m->queue[0].value;
        const uint8_t bytes = m->queue[0].bytes;
        if (m->policy && piano_mca_write_allowed_for(m, property, value, bytes)) {
            zero(out, PIANO_MCA_REQUEST_BYTES);
            header(out, PIANO_MCA_OWNER, PIANO_MCA_OP_WRITE);
            put32(out + 12, property);
            put32(out + 16, ++m->seq);
            if (bytes == 1) out[20] = (uint8_t)value;
            else if (bytes == 16) for (unsigned w = 0; w < 4; ++w) put32(out + 20 + 4 * w, kOtgConfig[w]);
            else put32(out + 20, value);
            m->sent_property = property;
            m->sent_opcode = PIANO_MCA_OP_WRITE;
            m->in_flight = 1;
            m->sent_write = 1;
            return PIANO_MCA_REQUEST_BYTES;
        }
        m->refused++;
        m->events |= McaEvRefused;
        for (unsigned i = 1; i < m->queued; ++i) m->queue[i - 1] = m->queue[i];
        m->queued--;
    }
    if (m->cursor == NO_CYCLE || m->cursor >= McaFields) return 0;
    zero(out, PIANO_MCA_REQUEST_BYTES);
    header(out, PIANO_MCA_OWNER, PIANO_MCA_OP_READ);
    put32(out + 12, kFields[m->cursor].property);
    put32(out + 16, ++m->seq);
    m->sent_property = kFields[m->cursor].property;
    m->sent_opcode = PIANO_MCA_OP_READ;
    m->in_flight = 1;
    return PIANO_MCA_REQUEST_BYTES;
}

uint32_t piano_mca_pan_next(PianoMca *m, uint8_t out[PIANO_MCA_PAN_REQUEST_BYTES])
{
    if (m->pan_in_flight) return 0;
    uint32_t command, argument = 0;
    if (m->pan_enable) {
        command = PIANO_MCA_PAN_ENABLE;
        m->pan_enable = 0;
    } else if (m->pan_pending) {
        while (!((m->pan_pending >> argument) & 1)) argument++;
        m->pan_pending &= (uint8_t)~(1u << argument);
        command = PIANO_MCA_PAN_ACK;
    } else {
        return 0;
    }
    zero(out, PIANO_MCA_PAN_REQUEST_BYTES);
    header(out, PIANO_MCA_OWNER_PAN, PIANO_MCA_PAN_WRITE);
    put32(out + 12, command);
    put32(out + 16, argument);
    m->pan_in_flight = 1;
    m->pan_cmd = (uint8_t)command;
    return PIANO_MCA_PAN_REQUEST_BYTES;
}

uint32_t piano_mca_ucsi_next(PianoMca *m, uint8_t out[PIANO_MCA_UCSI_REQUEST_BYTES])
{
    if (m->ucsi != 1) return 0;
    header(out, PIANO_MCA_OWNER_UCSI, PIANO_MCA_UCSI_READ);
    m->ucsi = 2;
    return PIANO_MCA_UCSI_REQUEST_BYTES;
}

void piano_mca_ucsi_timeout(PianoMca *m)
{
    if (m->ucsi != 2) return;
    m->ucsi = 4;
    m->ucsi_errors++;
    m->events |= McaEvUcsiSilent;
}

void piano_mca_allow_ucsi(PianoMca *m, int allow) {m->ucsi_allowed = allow != 0;}
void piano_mca_clamp_pdos(PianoMca *m, int on) {m->pdo_clamp = on != 0;}

/* ---- the policy ---- */
uint32_t piano_mca_icl_for(int type, uint32_t pdo5v_ma)
{
    switch (type) {
    case PIANO_MCA_TYPE_SDP: case PIANO_MCA_TYPE_FLOAT: case PIANO_MCA_TYPE_UNKNOWN:
        return PIANO_MCA_ICL_SDP_TARGET;
    case PIANO_MCA_TYPE_CDP: return 1500u;
    case PIANO_MCA_TYPE_DCP: case PIANO_MCA_TYPE_HVDCP: case PIANO_MCA_TYPE_HVDCP_3: case PIANO_MCA_TYPE_HVDCP_3_B:
    case PIANO_MCA_TYPE_HVDCP_3P5: case PIANO_MCA_TYPE_DCP_B:
        return PIANO_MCA_ICL_MAX_5V;
    case PIANO_MCA_TYPE_PD: case PIANO_MCA_TYPE_PD_VERIFY: case PIANO_MCA_TYPE_PD_PPS:
        /* Use the advertised 5 V PDO when available. */
        return pdo5v_ma >= PIANO_MCA_ICL_FLOOR ? min32(pdo5v_ma, PIANO_MCA_ICL_MAX_5V) : 1500u;
    default:
        return 500;
    }
}

uint32_t piano_mca_fcc_for(int tbat_valid, int32_t tbat_c, int hv)
{
    const uint32_t full = hv ? PIANO_MCA_FCC_9V : PIANO_MCA_FCC_5V;
    if (!tbat_valid || tbat_c < PIANO_MCA_TBAT_LOW) return PIANO_MCA_FCC_FLOOR;
    if (tbat_c <= PIANO_MCA_TBAT_HIGH || full <= PIANO_MCA_FCC_FLOOR) return full;
    const uint32_t degrees = (uint32_t)(tbat_c - PIANO_MCA_TBAT_HIGH);
    const uint32_t derate = degrees * 300u;
    return derate < full - PIANO_MCA_FCC_FLOOR ? full - derate : PIANO_MCA_FCC_FLOOR;
}

uint32_t piano_mca_pdo_fixed(const PianoMca *m, uint32_t mv)
{
    for (unsigned i = 0; i < m->pdos; ++i)
        if (m->pdo[i][0] == mv && m->pdo[i][1] == mv) return m->pdo[i][2];
    return 0;
}

static int queue_into(PianoMca *m, uint32_t property, uint32_t value, uint8_t bytes, unsigned room)
{
    for (unsigned i = 0; i < m->queued; ++i)
        if (m->queue[i].property == property) {m->queue[i].value = value; m->queue[i].bytes = bytes; return 0;}
    if (m->queued >= room) return -2;
    m->queue[m->queued].property = property;
    m->queue[m->queued].value = value;
    m->queue[m->queued].bytes = bytes;
    m->queued++;
    return 0;
}

static void queue_write(PianoMca *m, uint32_t property, uint32_t value, uint8_t bytes)
{
    (void)queue_into(m, property, value, bytes, sizeof m->queue / sizeof m->queue[0]);
}

void piano_mca_use_external_policy(PianoMca *m, int stop, int pps, int qc3)
{
    m->external = 1;
    m->stop_allowed = m->policy && stop;
    m->pps_allowed = m->policy && pps;
    m->qc3_allowed = m->policy && qc3;
}

void piano_mca_allow_fast(PianoMca *m, int fcc_fast, int fv_hot)
{
    m->fcc_fast = (uint8_t)(m->policy && m->external && fcc_fast);
    m->fv_hot = (uint8_t)(m->policy && m->external && fv_hot);
}

void piano_mca_allow_icl(PianoMca *m, uint32_t max_ma)
{
    m->icl_max = m->policy && m->external && max_ma > PIANO_MCA_ICL_MAX_9V ? min32(max_ma, PIANO_MCA_ICL_MAX_RP) : 0;
}

int piano_mca_queue(PianoMca *m, uint32_t property, uint32_t value, uint8_t bytes)
{
    if (!m->policy || !m->external || !piano_mca_write_allowed_for(m, property, value, bytes)) {
        m->refused++;
        m->events |= McaEvRefused;
        return -1;
    }
    const int r = queue_into(m, property, value, bytes, sizeof m->queue / sizeof m->queue[0]);
    if (!r) m->settled = 0;   /* something is to be written: this generation is not configured yet */
    return r;
}

static void hv_step(PianoMca *m, int type)
{
    const int32_t bus = m->value[McaBusVoltage];
    switch (m->hv) {
    case McaHvOff:
        if (m->attach_cycles >= HV_ASK_AFTER && is_pd(type) && piano_mca_pdo_fixed(m, 9000) &&
            !(piano_mca_has(m, McaVerify) && m->value[McaVerify]) && bus < 6000000) {
            queue_write(m, PIANO_MCA_PD_FIXED, 9000, 4);
            m->hv = McaHvAsked;
            m->hv_checks = 0;
            m->events |= McaEvHvAsked;
        }
        break;
    case McaHvAsked:
        if (bus >= HV_MIN_UV && bus <= HV_MAX_UV) {
            m->hv = McaHvOn;
            m->events |= McaEvHvOn;
        } else if (++m->hv_checks >= HV_CHECKS) {
            queue_write(m, PIANO_MCA_PD_FIXED, 5000, 4);
            m->hv = McaHvBlocked;
            m->events |= McaEvHvBlocked;
        }
        break;
    case McaHvOn:
        if (bus < HV_LOST_UV) {m->hv = McaHvBlocked; m->events |= McaEvHvBlocked;}
        break;
    default:
        break;
    }
}

#define BOARD_TRIES 5
/* The stock board configuration before any policy write; true while it is still being sent (the policy waits a cycle). */
static int board(PianoMca *m)
{
    if (!m->board_allowed || m->board_done == 7) return 0;
    if (m->board_tries >= BOARD_TRIES) {
        if (m->board_tries == BOARD_TRIES) {m->board_tries++; m->events |= McaEvBoardGaveUp;}
        return 0;
    }
    m->board_tries++;
    if (!(m->board_done & 1)) queue_write(m, PIANO_MCA_CP_STATE, 1, 1);
    if (!(m->board_done & 2)) queue_write(m, PIANO_MCA_OTG_CFG, 0, 16);
    if (!(m->board_done & 4)) queue_write(m, PIANO_MCA_CID_CFG, PIANO_MCA_CID_VALUE, 4);
    return 1;
}

int piano_mca_board_settled(const PianoMca *m)
{
    return !m->board_allowed || m->board_done == 7 || m->board_tries > BOARD_TRIES;
}

static void policy(PianoMca *m)
{
    if (!m->policy) return;
    if (m->external) {(void)board(m); return;}   /* ChargePolicy decides the rest (the owner queues it) */
    if (board(m)) return;
    if (!piano_mca_has(m, McaBusVoltage)) return;
    const int attached = m->value[McaBusVoltage] > ONLINE_UV;
    if (!attached) {
        if (m->attached) {
            /* The firmware keeps the last values for the next source (a weak port would get them): back to its own. */
            m->events |= McaEvDetach;
            if (m->icl_set > PIANO_MCA_ICL_FLOOR) queue_write(m, PIANO_MCA_ICL, PIANO_MCA_ICL_FLOOR, 4);
            if (m->fcc_set && m->fcc_set != PIANO_MCA_FCC_FLOOR) queue_write(m, PIANO_MCA_FCC, PIANO_MCA_FCC_FLOOR, 4);
        }
        m->attached = 0;
        reset_attach(m);
        return;
    }
    if (!m->attached) {
        m->attached = 1;
        reset_attach(m);
        m->events |= McaEvAttach;
    }
    if (m->attach_cycles < 255) m->attach_cycles++;
    const int type = piano_mca_has(m, McaType) ? m->value[McaType] : PIANO_MCA_TYPE_UNKNOWN;
    if (m->hv_allowed) hv_step(m, type);
    const int weak_source = type == PIANO_MCA_TYPE_SDP || type == PIANO_MCA_TYPE_FLOAT || type == PIANO_MCA_TYPE_UNKNOWN;
    const int hv = is_pd(type) && m->hv == McaHvOn;
    uint32_t icl = piano_mca_icl_for(type, piano_mca_pdo_fixed(m, 5000));
    if (hv) {
        const uint32_t pdo9 = piano_mca_pdo_fixed(m, 9000);
        icl = pdo9 ? min32(pdo9, PIANO_MCA_ICL_MAX_9V) : PIANO_MCA_ICL_FLOOR;
    } else if (weak_source) {
        const int32_t bus = m->value[McaBusVoltage];
        if (bus < 4350000) m->sdp_backoff = 2;
        else if (bus < 4450000 && m->sdp_backoff == 0) m->sdp_backoff = 1;
        if (m->sdp_backoff == 1) icl = 900u;
        /* The xuanyuan ADSP returns zero for AICL_ENABLE even with hardware AICL active. */
        if (m->sdp_backoff == 2) icl = 500u;
    }
    /* The firmware's pack temperature when it has one a battery can have, else the gauges'. */
    const int fw_tbat = piano_mca_has(m, McaTbat) && m->value[McaTbat] > -20 && m->value[McaTbat] < 80;
    const uint32_t fcc = piano_mca_fcc_for(fw_tbat || m->ext_tbat_valid, fw_tbat ? m->value[McaTbat] : m->ext_tbat_c, hv);
    if (icl != m->icl_want) {m->icl_want = icl; m->icl_tries = 0;}
    if (fcc != m->fcc_want) {m->fcc_want = fcc; m->fcc_tries = 0;}
    const int aicl_limited = weak_source && m->icl_set == icl &&
        piano_mca_has(m, McaAiclEnable) && m->value[McaAiclEnable] == 1 &&
        piano_mca_has(m, McaIcl) && m->value[McaIcl] < (int32_t)icl;
    const int icl_off = piano_mca_has(m, McaIcl) ? (m->value[McaIcl] > (int32_t)icl + 50 ||
        m->value[McaIcl] < (int32_t)icl - (weak_source ? 0 : 50)) : m->icl_set != icl;
    if (icl_off && !aicl_limited && m->icl_tries < TRIES) {queue_write(m, PIANO_MCA_ICL, icl, 4); m->icl_tries++;}
    if (m->fcc_set != fcc && m->fcc_tries < TRIES) {queue_write(m, PIANO_MCA_FCC, fcc, 4); m->fcc_tries++;}
    /* The input path itself: the firmware can hold it suspended whatever the limit and the enable bit say (§5c). Only with
     * piano-power-unsuspend, and only 0 is ever written. */
    if (m->unsuspend_allowed && piano_mca_has(m, McaInputSuspend) && m->value[McaInputSuspend] && m->unsuspend_tries < TRIES) {
        queue_write(m, PIANO_MCA_INPUT_SUSPEND, 0, 1);
        m->unsuspend_tries++;
    }
    if (piano_mca_has(m, McaChargeEnable) && !m->value[McaChargeEnable] && m->enable_tries < TRIES) {
        queue_write(m, PIANO_MCA_CHARGE_ENABLE, 1, 1);
        m->enable_tries++;
    }
}

static void advance(PianoMca *m)
{
    m->in_flight = 0;
    m->cursor++;
    skip_to_wanted(m);
}

/* The writes of a cycle go out before the next cycle: a remembered refresh waits for them (writes_done starts it). */
static int finish(PianoMca *m)
{
    if (m->cursor == NO_CYCLE || m->cursor < McaFields) return 0;
    m->cursor = NO_CYCLE;
    m->cycles++;
    policy(m);
    m->settled = !m->queued && !m->sent_write;
    if (m->refresh_wanted && !m->queued) {m->refresh_wanted = 0; piano_mca_refresh(m);}
    return 1;
}

static void drop_write(PianoMca *m)
{
    for (unsigned i = 1; i < m->queued; ++i) m->queue[i - 1] = m->queue[i];
    m->queued--;
    if (!m->queued) {m->refresh_wanted = 0; piano_mca_refresh(m);}  /* read the results back */
}

void piano_mca_timeout(PianoMca *m)
{
    if (!m->in_flight) return;
    m->timeouts++;
    if (m->aux && m->aux->in_flight) {
        m->in_flight = m->aux->in_flight = 0;
        m->aux->result = -60;
        m->aux->reply_len = 0;
        m->aux->done = 1;
        return;
    }
    if (m->sent_write) {
        /* the write counts as tried; its result is unknown until its answer comes after all (McaLateWritten) */
        m->in_flight = m->sent_write = 0;
        m->last_property = m->queue[0].property;
        m->last_value = m->queue[0].value;
        m->last_result = -60;
        m->late_pending = 1;
        m->late_seq = m->seq;
        m->late_property = m->queue[0].property;
        m->late_value = m->queue[0].value;
        m->writes_failed++;
        m->events |= McaEvWrite;
        drop_write(m);
        return;
    }
    m->valid &= ~(1u << m->cursor);
    advance(m);
    finish(m);
}

void piano_mca_pan_timeout(PianoMca *m)
{
    if (!m->pan_in_flight) return;
    m->pan_in_flight = 0;
    /* No answer to the enable: the owner is not served now (kernel.md §3.1); the acks are not retried either. */
    if (m->pan_cmd == PIANO_MCA_PAN_ENABLE && !m->pan_enabled) {m->pan_enabled = 2; m->events |= McaEvPanSilent;}
}

void piano_mca_allow_unsuspend(PianoMca *m, int allow)
{
    m->unsuspend_allowed = m->policy && allow;
}

void piano_mca_allow_board(PianoMca *m, int allow)
{
    m->board_allowed = m->policy && allow;
}

void piano_mca_battery_temperature(PianoMca *m, int valid, int32_t celsius)
{
    m->ext_tbat_valid = valid != 0;
    m->ext_tbat_c = celsius;
}

int piano_mca_configured(const PianoMca *m)
{
    return m->settled && !m->queued && !m->sent_write && m->pan_enabled != 0;
}

uint32_t piano_mca_take_events(PianoMca *m)
{
    const uint32_t e = m->events;
    m->events = 0;
    return e;
}

static int receive_pan(PianoMca *m, const uint8_t *data, uint32_t length)
{
    const uint32_t opcode = le32(data + 8) & 0xff;
    if (opcode == PIANO_MCA_PAN_WRITE) {
        if (!m->pan_in_flight) {m->ignored++; return McaIgnored;}
        m->pan_in_flight = 0;
        m->pan_acks++;   /* the answers to our writes (the enable's included); they carry nothing else */
        if (m->pan_cmd == PIANO_MCA_PAN_ENABLE && m->pan_enabled != 1) {m->pan_enabled = 1; m->events |= McaEvPanEnabled;}
        return McaPanDone;
    }
    if (opcode == PIANO_MCA_PAN_NOTIFY && length >= 13 && data[12] < PIANO_MCA_PAN_PORTS) {
        m->pan_notifies++;
        m->pan_pending |= (uint8_t)(1u << data[12]);
        return McaPanNotified;
    }
    m->ignored++;
    return McaIgnored;
}

static int receive_ucsi(PianoMca *m, const uint8_t *data, uint32_t length)
{
    const uint32_t opcode = le32(data + 8) & 0xff;
    if (opcode == PIANO_MCA_UCSI_NOTIFY) {m->ucsi_notifies++; return McaUcsiNotified;}
    if (opcode != PIANO_MCA_UCSI_READ || m->ucsi != 2 || length < 12 + 8 + 4) {m->ignored++; return McaIgnored;}
    const uint32_t bytes = length - 12 - 4;   /* the buffer between the header and the return code */
    m->ucsi_bytes = bytes;
    m->ucsi_version = (uint16_t)(data[12] | data[13] << 8);
    m->ucsi_cci = le32(data + 16);
    m->ucsi_ret = le32(data + 12 + bytes);
    if (m->ucsi_ret) m->ucsi_errors++;
    else m->ucsi_reads++;
    m->ucsi = 3;
    return McaUcsiDone;
}

/* The firmware took a write. A limit it took may be written again if it later reads otherwise; the tries count refusals in a row.
 * The enable bit is not: if the firmware clears it again, it means to. */
static void taken(PianoMca *m, uint32_t property, uint32_t value)
{
    m->writes_ok++;
    if (property == PIANO_MCA_ICL) {m->icl_set = value; m->icl_tries = 0;}
    const uint8_t bit = property == PIANO_MCA_CP_STATE ? 1 : property == PIANO_MCA_OTG_CFG ? 2 : property == PIANO_MCA_CID_CFG ? 4 : 0;
    if (bit && m->board_done != 7) {
        m->board_done |= bit;
        if (m->board_done == 7) m->events |= McaEvBoardDone;
    }
    if (property == PIANO_MCA_FCC) {m->fcc_set = value; m->fcc_tries = 0;}
}

int piano_mca_receive(PianoMca *m, const uint8_t *data, uint32_t length)
{
    if (!data || length < 12) {m->ignored++; return McaIgnored;}
    const uint32_t owner = le32(data), type = le32(data + 4), opcode = le32(data + 8);
    if (owner == PIANO_MCA_OWNER_PAN) return receive_pan(m, data, length);
    if (owner == PIANO_MCA_OWNER_UCSI) return receive_ucsi(m, data, length);
    if (owner != PIANO_MCA_OWNER) {m->ignored++; return McaIgnored;}
    if (type == PIANO_MCA_TYPE_NOTIFY) {
        m->notifications++;
        piano_mca_refresh(m);
        return McaNotified;
    }
    if (type != PIANO_MCA_TYPE_REQUEST || length != PIANO_MCA_RESPONSE_BYTES) {m->ignored++; return McaIgnored;}
    const uint32_t property = le32(data + 12), retcode = le32(data + 16), seq = le32(data + 20);
    /* the answer to a write the owner's timer gave up on: taken now (the request in flight, if any, has a later sequence) */
    if (m->late_pending && opcode == PIANO_MCA_OP_WRITE && seq == m->late_seq && property == m->late_property &&
        !(m->in_flight && seq == m->seq)) {
        m->late_pending = 0;
        m->late_answers++;
        m->last_property = property;
        m->last_value = m->late_value;
        m->last_result = (int32_t)retcode;
        if (!retcode) taken(m, property, m->late_value);
        return McaLateWritten;
    }
    if (m->aux && m->aux->in_flight && m->in_flight && seq == m->seq && property == m->sent_property && opcode == m->sent_opcode) {
        PianoMcaAux *a = m->aux;
        m->in_flight = a->in_flight = 0;
        a->result = (int32_t)retcode;
        a->reply_len = 0;
        if (!retcode && !a->write) {
            const uint32_t have = length - 24, want = a->len;
            const uint32_t n = have < want ? have : want;
            for (uint32_t i = 0; i < n; i++) a->reply[i] = data[24 + i];
            a->reply_len = (uint8_t)n;
            if (n < want) a->result = -61;   /* a short answer */
        }
        a->done = 1;
        return McaAuxDone;
    }
    if (!m->in_flight || seq != m->seq || property != m->sent_property || opcode != m->sent_opcode) {
        m->ignored++;
        m->ignored_answers++;
        m->ignored_opcode = opcode;
        m->ignored_property = property;
        m->ignored_seq = seq;
        m->ignored_retcode = retcode;
        m->ignored_in_flight = m->in_flight ? m->seq : 0;
        return McaIgnored;
    }
    if (m->sent_write) {
        m->in_flight = m->sent_write = 0;
        const uint32_t value = m->queue[0].value;
        m->last_property = property;
        m->last_value = value;
        m->last_result = (int32_t)retcode;
        if (!retcode) taken(m, property, value);
        else m->writes_failed++;
        m->events |= McaEvWrite;
        drop_write(m);
        return McaWritten;
    }
    m->answers++;
    const unsigned field = m->cursor;
    const uint8_t *payload = data + 24;
    const uint32_t have = length - 24;
    if (retcode) {
        m->errors++;
        m->valid &= ~(1u << field);
    } else if (field == McaPdos) {
        m->pdos = 0;
        zero(m->pdo, sizeof m->pdo);
        int good = have >= 7 * 12;
        uint32_t odd = 0;
        /* charge/mipps2 (MIPPS-RDO.md): every slot at its own position. The source's object n is slot n - 1, also after an empty
         * slot (a verified MiPPS adapter's vendor objects; the firmware re-requested object 5 or 7 of a 2-object list on 11-24). An
         * empty slot stays empty; a slot this codec cannot use (outside every PD field) is left empty and marked in bits 8-14 of
         * value[McaPdos] (the count is bits 0-7); only an unusable first object (vSafe5V) discards the list. */
        for (unsigned i = 0; good && i < 7; ++i) {
            const uint32_t lo = le32(payload + 12 * i), hi = le32(payload + 12 * i + 4);
            uint32_t ma = le32(payload + 12 * i + 8);
            if (!lo && !hi && !ma) {if (!i) break; continue;}
            /* a 67 W PPS object (e.g. 3.3-11 V 6.1 A) is still the source's list: at most 5 A of it is ever used */
            if (m->pdo_clamp && ma > 5000 && ma <= (lo == hi ? 10230u : 6350u)) ma = 5000;
            if (lo < 3300 || hi < lo || hi > 21000 || !ma || ma > 5000) {
                if (!i) {good = 0; break;}
                odd |= 1u << i;
                continue;
            }
            m->pdo[i][0] = lo; m->pdo[i][1] = hi; m->pdo[i][2] = ma;
            m->pdos = (uint8_t)(i + 1);
        }
        if (odd) m->errors++;
        m->value[field] = good ? (int32_t)(m->pdos | odd << 8) : 0;
        if (good) m->valid |= 1u << field;
        else {m->pdos = 0; m->valid &= ~(1u << field); m->errors++;}
    } else if (have >= (one_byte(field) ? 1u : 4u)) {
        m->value[field] = one_byte(field) ? payload[0] : (int32_t)le32(payload);
        m->valid |= 1u << field;
    } else {
        m->errors++;
        m->valid &= ~(1u << field);
    }
    advance(m);
    return finish(m) ? McaCycleDone : McaAnswer;
}

const char *piano_mca_status_name(int32_t status)
{
    switch (status) {
    case 1: return "charging";
    case 2: return "discharging";
    case 3: return "not charging";
    case 4: case 5: return "full";
    default: return "unknown";
    }
}

const char *piano_mca_property_name(uint32_t property)
{
    switch (property) {
    case PIANO_MCA_ICL: return "input limit";
    case PIANO_MCA_AICL_ENABLE: return "AICL enable";
    case PIANO_MCA_FCC: return "charge current";
    case PIANO_MCA_CHARGE_ENABLE: return "charge enable";
    case PIANO_MCA_PD_FIXED: return "PD fixed request";
    case PIANO_MCA_PPS: return "PPS request";
    case PIANO_MCA_QC_PULSE: return "QC3 pulse";
    case PIANO_MCA_QC_VOLT: return "QC voltage request";
    case PIANO_MCA_INPUT_SUSPEND: return "input suspend";
    case PIANO_MCA_CP_STATE: return "CP state";
    case PIANO_MCA_OTG_CFG: return "OTG configuration";
    case PIANO_MCA_CID_CFG: return "CID configuration";
    case PIANO_MCA_TERM_VOLT: return "float voltage";
    default: return "property";
    }
}

const char *piano_mca_type_name(int type)
{
    static const char *const names[] = {"unknown", "SDP", "CDP", "DCP", "float", "HVDCP", "HVDCP3", "HVDCP3B", "HVDCP3.5", "Type-C",
                                        "PD", "PD PPS", "PD (verified)", "13", "ACA", "DCP"};
    return type >= 0 && type < (int)(sizeof names / sizeof names[0]) ? names[type] : "other";
}
