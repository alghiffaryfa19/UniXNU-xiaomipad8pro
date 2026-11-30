// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano: the SC8541 charge-pump session (ChargePumpSession.h). Pure C: no I/O, no allocation, no clock but sys->now_ms.
#include "ChargePumpSession.h"

static void zero(void *p, unsigned n) {uint8_t *b = (uint8_t *)p; while (n--) *b++ = 0;}
static uint32_t umin(uint32_t a, uint32_t b) {return a < b ? a : b;}
static uint32_t umax(uint32_t a, uint32_t b) {return a > b ? a : b;}
static int32_t iabs(int32_t v) {return v < 0 ? -v : v;}
static int32_t dc_floor(int32_t dc) {return dc >= 0 ? dc / 10 : -((-dc + 9) / 10);}
static int32_t dc_ceil(int32_t dc) {return dc >= 0 ? (dc + 9) / 10 : -(-dc / 10);}

#define WAKE_SETTLE_MS 10000u      /* awake this long before a session may start (and after every wake) */
#define BUCK_HOLD_MS 20000u        /* the buck's barrier taken within this, else the session gives up (no fault) */
#define START_TIMEOUT_MS 3000u     /* the start voltage: contract and bus within this of the request */
#define START_TRIES 2u
#define ENABLE_TIMEOUT_MS 1000u    /* CHG_EN reads set within this of START (the CHG_EN latency) */
#define QC_ALIGN_STALL_MAX 10u
#define QC_ALIGN_TIMEOUT_MS 120000u
#define SOURCE_HEADROOM_MA 200u
#define BUCK_PAUSE_TIMEOUT_MS 3000u
#define OPEN_FIRST_MS 300u         /* the first opening step 300 ms after the enable, */
#define OPEN_STEP_MS 200u          /* then every 200 ms, */
#define OPEN_STEP_MV 40u           /* +40 mV each, */
#define OPEN_TRIES 10u             /* at most 10, */
#define OPEN_IBUS_MA 600           /* until the pump carries this on the bus */
#define CC_MS 700u
#define CC_MCA_MS 500u             /* OWNER-0450: faster CC regulation under cp-mca */
#define CV_MS 500u
#define REG_STEP_MV 20u
#define REG_DOWN_MAX_MV 200u
#define REG_BAND_BELOW_MA 200      /* the bus held within 200 mA below the target */
#define GUARD_STOP_LIMIT 3u
#define IBAT_HEADROOM_MA 400
#define REG_ABOVE_MA 100
#define REG_WELL_ABOVE_MA 500
#define REG_IBUS_PER_STEP_MA 140   /* ~140 mA per 20 mV */
#define VBUS_STAGE_MARGIN_MV 1200  /* the pump's bus at most 2 x VBAT + 1200 at the stage */
#define VBUS_REQ_MARGIN_MV 2000    /* the request at most 2 x VBAT + 2000; the pump's bus above that: a fault */
#define START_BUS_BELOW_MV 500     /* the bus at the start: within -500 / +300 mV of the request (the cable drop) */
#define START_BUS_ABOVE_MV 300
#define START_CONTRACT_MV 100
#define VOLT_PENDING_MS 2000u      /* a voltage request not answered within this counts as an error */
#define STOP_STUCK_MS 2000u        /* CHG_EN still set this long after STOP: stuck (the driver's guard stops again) */
#define STOP_RESEND_MS 500u
#define PIANO_CPS_INPUT_LOST_MV 4000   /* the pump's VBUS below this: no source (a detach seen on the pump's own ADC) */
#define STOP_GUARD_MS (PIANO_CP_GUARD_MS + 100u)   /* the driver's guard re-reads CHG_EN 500 ms after a stop: the source waits for it */
#define RETRY_FAULT_MS 60000u      /* after a fault exit (below the latch) */
#define RETRY_FAULT_MCA_MS 15000u  /* OWNER-0450: prompt transient-fault retry under cp-mca */
#define RETRY_TAPER_MS 300000u     /* after the taper hands over to the buck */
#define RETRY_TAPER_MCA_MS 60000u  /* OWNER-0450: prompt re-probe if load pulls VBAT down */
#define RETRY_OTHER_MS 30000u
#define RETRY_OTHER_MCA_MS 5000u   /* OWNER-0450: prompt re-probe after fallback/contract/thermal exit */
#define LATCH_MCA_DEFAULT 5u       /* OWNER-0450: up to 5 transient fault retries/attach; LOST/STUCK still latch immediately */
#define CV_ENTER_MV 40             /* CV from this far below the session's voltage limit */
#define CV_HOLD_MV 10
#define CV_STEP_MA 100u
#define CELL_SOFT_MARGIN_MA 2000   /* one pack above half the target plus this, two polls in a row: cell OCP */
#define CELL_SOFT_STRIKES 2u
#define DERATE_STEP_MA 200u
#define DERATE_FLOOR_MA 1000u
#define DERATE_BACK_MA 50u         /* a quarter as fast */
#define BUSOCP_MARGIN_MA 1000u
#define BUSOCP_STEP_MA 250u        /* reprogram when the wanted value moves by at least one register step */
#define START_HYS_MV 13            /* start below the limit by this (the curve's own start hysteresis) */

/* Leave the buck room to finish below its 4400 mV or normal-full 4480 mV float. */
static int32_t cv_mv(const PianoCpConfig *c, const PianoCpState *s)
{
    if (c->parity) {
        if (s->curve.profile == PIANO_CHG_CP_WARM) return 4053;
        if (s->curve.profile == PIANO_CHG_CP_COLD || s->curve.profile == PIANO_CHG_CP_COOL) return 4493;
        if (s->curve.profile == PIANO_CHG_CP_FFC) return 4540;
    }
    return c->full_charge ? 4473 : 4387;
}
/* cfg.parity's stock gate values (ChargePumpSession.h); off: this file's conservative ones */
static uint32_t ibat_cap_ma(const PianoCpConfig *c) {return c->parity ? PIANO_CPS_PARITY_IBAT_MAX_MA : PIANO_CPS_IBAT_MAX_MA;}
static int32_t start_max_mv(const PianoCpConfig *c) {return c->parity ? (int32_t)PIANO_CPS_PARITY_VBAT_START_MAX_MV : PIANO_CPS_VBAT_START_MAX_MV;}
static int tbat_start_min_c(const PianoCpConfig *c) {return c->parity ? PIANO_CPS_PARITY_TBAT_START_MIN : PIANO_CPS_TBAT_START_MIN;}
static int tbat_exit_min_c(const PianoCpConfig *c) {return c->parity ? PIANO_CPS_PARITY_TBAT_START_MIN : PIANO_CPS_TBAT_EXIT_MIN;}
static uint32_t apdo_floor_ma(const PianoCpConfig *c) {return c->parity || c->fast ? PIANO_CPS_MCA_APDO_MIN_MA : PIANO_CPS_APDO_MIN_MA;}

static void sample_cell_zone(const PianoCpSys *y, PianoCpState *s)
{
    if (!y->gauges_valid || !y->cells_valid) return;
    static const uint8_t edges[] = {8, 13, 18};
    uint8_t zone = 0;
    for (unsigned i = 0; i < sizeof edges; ++i) {
        const int edge = edges[i];
        if (y->t_cool_dc < 10 * edge + (s->cell_zone_valid && s->cell_zone < edge ? 20 : 0)) break;
        zone = edges[i];
    }
    if (!s->cell_zone_valid || y->t_warm_dc >= 180 || dc_floor(y->t_warm_dc) <= 16)
        s->cold_fv = y->t_warm_dc < 180;
    s->cell_zone = zone;
    s->cell_zone_valid = 1;
}

/* Factory illuminated high-load virtual-skin trips and 2:1 wired_thermal rows.
 * A missing sample retains the last restriction. */
static const struct {int16_t trip_dc, clear_dc; uint8_t level;} kSkinSteps[] = {
    {350, 320, 1}, {370, 350, 2}, {390, 370, 8},
    {400, 390, 9}, {440, 420, 12}, {450, 440, 15}
};

uint32_t piano_cp_wired_limit(unsigned level)
{
    /* Level zero removes the thermal vote. Nonzero levels index the captured
     * wired_thermal DIV2 column starting at row zero. */
    static const uint16_t ma[] = {PIANO_CPS_PARITY_IBAT_MAX_MA, 10500, 9000, 8000, 7000, 6200, 5500, 5000,
                                  4400, 3600, 3000, 2500, 2000, 1500, 1000, 700};
    return level < sizeof ma / sizeof ma[0] ? ma[level] : 0;
}

static void sample_skin(const PianoCpSys *y, PianoCpState *s)
{
    if (!y->skin_valid) return;
    while (s->skin_stage < sizeof kSkinSteps / sizeof kSkinSteps[0] &&
           y->t_skin_dc >= kSkinSteps[s->skin_stage].trip_dc) ++s->skin_stage;
    while (s->skin_stage && y->t_skin_dc <= kSkinSteps[s->skin_stage - 1].clear_dc) --s->skin_stage;
}

static uint32_t thermal_limit(const PianoCpSys *y, const PianoCpState *s)
{
    unsigned level = s->skin_stage ? kSkinSteps[s->skin_stage - 1].level : 0;
    /* Independent local contact guard: use wired levels 1 and 5 before the 50 C stop. */
    if (y->conn_valid && y->t_conn_dc >= 480) level = umax(level, 5);
    else if (y->conn_valid && y->t_conn_dc >= 450) level = umax(level, 1);
    return piano_cp_wired_limit(level);
}

static uint8_t *guard_strikes(PianoCpState *s, int reason)
{
    switch (reason) {
    case PIANO_CPS_EXIT_CONN: return &s->connector_stops;
    case PIANO_CPS_EXIT_TBAT: return &s->battery_temp_stops;
    case PIANO_CPS_EXIT_IBAT_HIGH: return &s->battery_current_stops;
    case PIANO_CPS_EXIT_SAFETY: return &s->safety_stops;
    default: return 0;
    }
}

static int restart_margin(const PianoCpSys *y, const PianoCpState *s)
{
    if ((s->connector_stops || s->safety_stops) && y->t_conn_dc >= 450) return 0;
    if ((s->battery_temp_stops || s->safety_stops) && (y->t_cool_dc < 100 || y->t_warm_dc >= 530)) return 0;
    if ((s->battery_current_stops || s->safety_stops) &&
        y->ibat_a_ma + y->ibat_b_ma > (int32_t)PIANO_CPS_PARITY_IBAT_MAX_MA - IBAT_HEADROOM_MA) return 0;
    return 1;
}

void piano_cp_config_default(PianoCpConfig *c)
{
    zero(c, sizeof *c);
    c->latch_faults = PIANO_CPS_LATCH_DEFAULT;
}

void piano_cp_init(PianoCpState *s)
{
    zero(s, sizeof *s);
    s->derate_ma = PIANO_CPS_IBAT_MAX_MA;
}

static const char *const kStates[PIANO_CPS_STATES] = {
    "idle", "buck-hold", "set-start", "enabling", "opening", "cc", "cv", "stopping", "latched"};
const char *piano_cp_state_name(int state) {return state >= 0 && state < PIANO_CPS_STATES ? kStates[state] : "?";}

static const char *const kExits[PIANO_CPS_EXIT_REASONS] = {
    "none", "detach", "sleep", "disarm", "health", "gauge", "tbat", "connector", "taper", "contract", "buck", "loan",
    "pump-fault", "tdie", "cell-ocp", "bus-high", "watchdog", "open-fail", "enable-fail", "start-fail", "errors", "stuck", "lost", "safety", "i2c", "auth-lost", "ibat-high"};
const char *piano_cp_exit_name(int reason) {return reason >= 0 && reason < PIANO_CPS_EXIT_REASONS ? kExits[reason] : "?";}

static int is_fault(int reason) {return reason >= PIANO_CPS_EXIT_FAULT_FIRST && reason <= PIANO_CPS_EXIT_LOST;}
static int in_session(int state) {return state >= PIANO_CPS_BUCK_HOLD && state <= PIANO_CPS_CV;}
static int qc_kind(uint8_t k) {return k == PIANO_CPS_SRC_QC3B || k == PIANO_CPS_SRC_QC35;}
static uint32_t qc_step_mv(uint8_t k) {return k == PIANO_CPS_SRC_QC3B ? PIANO_CPS_QC3B_STEP_MV : PIANO_CPS_QC35_STEP_MV;}
static uint32_t qc_ibat_ma(uint8_t k) {return k == PIANO_CPS_SRC_QC3B ? PIANO_CPS_QC3B_IBAT_MA : PIANO_CPS_QC35_IBAT_MA;}
static uint32_t make_word(uint32_t mv, uint32_t ma) {return (mv / 20u) << 16 | (ma / 50u);}

static int adc_has(const struct piano_cp_in *d, int ch) {return (int)((d->adc.valid >> ch) & 1u);}
/* every driver fault ends a session; UNARMED (a refused START) is reported as DISARM */
static uint32_t hard_faults(const struct piano_cp_in *d) {return d->faults & ~(uint32_t)PIANO_CP_FAULT_UNARMED;}

static uint32_t source_budget(const struct piano_cp_in *d)
{
    /* chgalign B2: the verified budget needs a PD_VERIFIED re-read from the firmware taken after the session's start
     * (post_start_verified, PianoPower's cp_post_start_verified), not the cache the start invalidated. Until then, and
     * whenever it is gone again, every word goes at the standard 5000 mA (Ubuntu: no budget above 5 A unless verified). */
    if (!d->mipps_verified || !d->post_start_verified) return PIANO_CP_BUDGET_STANDARD_MA;
    return umin(d->source_budget_ma ? d->source_budget_ma : PIANO_CP_BUDGET_VERIFIED_MA, PIANO_CP_BUDGET_VERIFIED_MA);
}

static uint32_t source_ibus_budget(const PianoCpSys *sys, const struct piano_cp_in *drv, uint32_t mv)
{
    uint32_t ma;
    if (sys->src_kind == PIANO_CPS_SRC_PPS) ma = umin(sys->apdo_ma, source_budget(drv));
    else if (qc_kind(sys->src_kind)) ma = qc_ibat_ma(sys->src_kind) / 2u;
    else return 0;
    ma = umin(ma, PIANO_CPS_POWER_MW * 1000u / umax(mv, PIANO_CPS_REQ_MIN_MV));
    return ma / 50u * 50u;
}

uint32_t piano_cp_ibus_budget(const PianoCpSys *sys, const struct piano_cp_in *drv, uint32_t mv)
{
    return umin(source_ibus_budget(sys, drv, mv), PIANO_CPS_STAGE_IBUS_MA);
}

static void profile_input(const PianoCpConfig *c, const PianoCpSys *sys, const struct piano_cp_in *drv,
                          const PianoCpState *s, PianoChargeCpInput *ci)
{
    ci->full_charge = c->full_charge && (!c->parity || drv->mipps_verified);
    ci->soc_valid = 1;
    ci->parity = c->parity;
    ci->t_cool_c = dc_floor(sys->t_cool_dc);
    if (c->parity && s->cell_zone_valid && s->cell_zone < 18)
        ci->t_cool_c = s->cell_zone;
    ci->t_warm_c = c->parity ? dc_floor(sys->t_warm_dc) : dc_ceil(sys->t_warm_dc);
    ci->soc_max_pct = sys->soc_pct;
}

static int32_t cell_fv_mv(const PianoCpState *s)
{
    if (s->curve.profile == PIANO_CHG_CP_WARM) return 4060;
    if (s->cell_zone < 18) return s->cold_fv ? 4500 : 4480;
    return s->curve.profile == PIANO_CHG_CP_FFC ? 4550 : 4480;
}

uint32_t piano_cp_ibat_target(const PianoCpConfig *c, const PianoCpSys *sys, const struct piano_cp_in *drv, PianoCpState *s,
                              int run, uint32_t vbus_mv)
{
    if (!sys->gauges_valid || !sys->cells_valid) return 0;
    PianoChargeCpInput ci;
    zero(&ci, sizeof ci);
    ci.now_ms = sys->now_ms;
    ci.t_valid = 1;
    profile_input(c, sys, drv, s, &ci);
    ci.verified = 1;   /* the curve's own gate means "a session may run"; what verification changes is the budget below */
    ci.running = (uint8_t)(run != 0);
    ci.vbat_max_mv = sys->vbat_max_mv;
    ci.vbat_min_mv = sys->vbat_min_mv;
    ci.cell_ma_max = iabs(sys->ibat_a_ma) > iabs(sys->ibat_b_ma) ? sys->ibat_a_ma : sys->ibat_b_ma;
    ci.ibat_ma = sys->ibat_a_ma + sys->ibat_b_ma;
    ci.apdo_ma = c->mca ? source_ibus_budget(sys, drv, vbus_mv) : piano_cp_ibus_budget(sys, drv, vbus_mv);
    ci.vbus_mv = vbus_mv;
    ci.parity = c->parity;
    uint32_t ma = piano_charge_cp_ibat_ma(&ci, &s->curve);
    if (!c->parity && c->mca && sys->src_kind == PIANO_CPS_SRC_PPS && (c->fast || drv->mipps_verified) &&
        ci.t_cool_c >= 15 && ci.t_warm_c < PIANO_CPS_TBAT_EXIT_MAX &&
        sys->vbat_min_mv >= PIANO_CPS_VBAT_MIN_MV && sys->vbat_max_mv < cv_mv(c, s) &&
        iabs(ci.cell_ma_max) < PIANO_CPS_CELL_OCP_MA) {
        /* Shared battery-current envelopes before allocating the SC8541 and buck shares. */
        uint32_t hi = drv->mipps_verified ?
                      (sys->vbat_max_mv < 4144 ? 12000u : sys->vbat_max_mv < 4300 ? 10650u : 9040u) :
                      (sys->vbat_max_mv < 4300 ? 8000u : 7230u);
        if (ci.t_cool_c < 18 || sys->t_warm_dc >= 440) hi = umin(hi, 4500u);
        else if (sys->t_warm_dc >= 420) hi = umin(hi, c->fast ? 6000u : 8000u);
        hi = umin(hi, 2u * ci.apdo_ma);
        ma = hi;
    }
    if (qc_kind(sys->src_kind)) ma = umin(ma, qc_ibat_ma(sys->src_kind));
    ma = umin(ma, c->parity ? thermal_limit(sys, s) : ibat_cap_ma(c));
    if (!c->mca) ma = umin(ma, 2u * PIANO_CPS_STAGE_IBUS_MA);
    if (!c->parity) ma = umin(ma, s->derate_ma);
    return ma;
}

int piano_cp_write_allowed(const PianoCpConfig *c, uint32_t property, uint32_t value, uint8_t bytes)
{
    if (property == PIANO_CHG_PPS) {
        const uint32_t mv = (value >> 16) * 20u, ma = (value & 0xffffu) * 50u;
        return bytes == 4 && mv >= PIANO_CPS_REQ_MIN_MV && mv <= PIANO_CPS_REQ_MAX_MV && ma >= 1000u &&
               ma <= PIANO_CP_BUDGET_VERIFIED_MA;
    }
    if (property == PIANO_CHG_QC_PULSE)
        return c->qc3 && (bytes == 1 || bytes == 4) && (value == PIANO_CHG_QC_UP || value == PIANO_CHG_QC_DOWN);
    return 0;
}

/* ---- one call's context ---- */
typedef struct {
    const PianoCpConfig *c;
    const PianoCpSys *sys;
    const struct piano_cp_in *drv;
    PianoCpState *s;
    PianoCpPlan *p;
    uint64_t now;
} Ctx;

static void set_state(Ctx *x, uint8_t st)
{
    x->s->state = st;
    x->s->state_ms = x->now;
}

static uint32_t ceiling_mv(const Ctx *x)
{
    uint32_t top = PIANO_CPS_REQ_MAX_MV;
    if (x->sys->src_kind == PIANO_CPS_SRC_PPS) top = umin(top, x->sys->apdo_max_mv);
    if (x->s->active_src == PIANO_CPS_SRC_QC3B) top = PIANO_CPS_QC3B_MAX_MV;
    if (x->s->active_src == PIANO_CPS_SRC_QC35) top = PIANO_CPS_QC35_MAX_MV;
    if (x->sys->vbat_max_mv > 0) top = umin(top, 2u * (uint32_t)x->sys->vbat_max_mv + VBUS_REQ_MARGIN_MV);
    return top;
}

static int volt_free(const Ctx *x)
{
    return !x->sys->volt_pending && !x->sys->mipps_cleanup_pending &&
           (!x->s->mca_authority || (x->sys->mca_ready && !x->sys->mca_blocked));
}

/* PPS: one word for mv; QC: one pulse up or down. 1 when a request goes out this call. */
static int ask_pps(Ctx *x, uint32_t mv, uint32_t renew_ma)
{
    if (x->s->active_src != PIANO_CPS_SRC_PPS || x->sys->src_kind != PIANO_CPS_SRC_PPS || !volt_free(x)) return 0;
    mv = mv / 20u * 20u;
    if (mv > ceiling_mv(x) || mv < umax(PIANO_CPS_REQ_MIN_MV, x->sys->apdo_min_mv)) return 0;
    const uint32_t cap = source_ibus_budget(x->sys, x->drv, mv);
    if (cap < 1000 || renew_ma > cap) return 0;
    const uint32_t ma = renew_ma ? renew_ma : cap, word = make_word(mv, ma);
    if (x->s->req_word && x->s->req_word != word) x->s->prev_req_word = x->s->req_word;
    x->s->req_mv = mv;
    x->s->req_ma = ma;
    x->s->req_word = word;
    x->s->request_ms = x->now;
    x->s->pps_sent_ms = x->now;
    x->p->out.req_valid |= PIANO_CP_REQ_PPS;
    x->p->out.pps_mv = mv;
    x->p->out.pps_ma = ma;
    x->p->pps_word = word;
    return 1;
}

static int32_t qc_measured_mv(const Ctx *x)
{
    if (x->s->state >= PIANO_CPS_OPENING && x->drv->switching && adc_has(x->drv, PIANO_CP_ADC_VBUS))
        return x->drv->adc.vbus_mv;
    return x->sys->bus_valid && (!x->sys->qc_ack_ms || x->sys->qc_bus_ms > x->sys->qc_ack_ms) ? x->sys->vbus_mv : 0;
}

static int ask_pulse(Ctx *x, int up)
{
    if (!qc_kind(x->s->active_src) || x->sys->src_kind != x->s->active_src || !volt_free(x)) return 0;
    const int32_t mv = qc_measured_mv(x);
    const int32_t step_mv = (int32_t)qc_step_mv(x->sys->src_kind);
    if (mv < PIANO_CPS_INPUT_LOST_MV || mv > (int32_t)PIANO_CPS_REQ_MAX_MV) return 0;
    const int32_t requested = mv + (up ? step_mv : -step_mv);
    if (requested < (int32_t)PIANO_CPS_REQ_MIN_MV || (up && requested > (int32_t)ceiling_mv(x))) return 0;
    x->p->out.req_valid |= PIANO_CPS_REQ_QC_PULSE;
    x->p->qc_pulse = up ? PIANO_CHG_QC_UP : PIANO_CHG_QC_DOWN;
    x->s->qc_pulses_want = x->sys->qc_pulses_taken + (up ? 1 : -1);
    x->s->req_mv = (uint32_t)requested;
    x->s->request_ms = x->now;
    return 1;
}

static int pps_response(const Ctx *x, int32_t below)
{
    const PianoCpSys *y = x->sys;
    const PianoCpState *s = x->s;
    if (!s->req_word || y->volt_pending || y->pps_taken_word != s->req_word || !y->bus_valid) return 0;
    if (s->mca_authority && (!y->mca_ready || y->mca_blocked || !y->pps_ack_ms ||
        y->pps_ack_ms < s->pps_sent_ms || y->pps_bus_ms < y->pps_ack_ms)) return 0;
    return y->vbus_mv >= (int32_t)s->req_mv - below && y->vbus_mv <= (int32_t)s->req_mv + START_BUS_ABOVE_MV;
}

/* a step of the regulation: +1 up, -n down (n steps of 20 mV for PPS; one pulse for QC) */
/* charge/mipps2 ladder: a PPS step up only once the previous one is confirmed: the word acknowledged by the firmware, nothing in
 * flight, the bus read and within -1200 / +300 mV of the request (the cable drop allowance, Ubuntu MCA_CP_VBUS_MAX_DELTA_MV), and no
 * pump fault. Steps down are never held back. */
static int up_confirmed(const Ctx *x)
{
    const PianoCpSys *y = x->sys;
    if (qc_kind(x->s->active_src)) return y->src_kind == x->s->active_src && !y->volt_pending;
    return x->s->active_src == PIANO_CPS_SRC_PPS && !hard_faults(x->drv) && pps_response(x, 1200);
}

static void step(Ctx *x, int dir, unsigned n)
{
    if (!dir) return;
    if (dir > 0 && !up_confirmed(x)) {x->p->events |= PIANO_CPS_EV_UNCONFIRMED; return;}
    if (qc_kind(x->s->active_src)) {(void)ask_pulse(x, dir > 0); return;}
    const uint32_t d = REG_STEP_MV * (n ? n : 1u);
    const uint32_t top = ceiling_mv(x);
    const uint32_t mv = dir > 0 ? umin(x->s->req_mv + d, top) :
                                  (x->s->req_mv > d + PIANO_CPS_REQ_MIN_MV ? x->s->req_mv - d : PIANO_CPS_REQ_MIN_MV);
    (void)ask_pps(x, mv, 0);
}

/* ---- the end of a session ---- */
static void finish(Ctx *x)
{
    PianoCpState *s = x->s;
    PianoCpPlan *p = x->p;
    /* the request the session left in force goes back to the buck's barrier */
    const int raised = qc_kind(s->active_src) ? (s->req_mv || x->sys->qc_pulses_taken || s->qc_pulses_want)
                    : s->active_src == PIANO_CPS_SRC_PPS && (s->req_word != 0 || x->sys->pps_taken_word != 0);
    const int same_source = !x->c->mca || ((x->sys->attached || (x->c->fast && x->sys->physical_sink)) && s->active_attach == x->sys->attach_seq &&
                                           s->active_service == x->sys->service_generation);
    if (raised && same_source) {
        p->handback = 1;
        if (qc_kind(s->active_src)) {
            p->handback_prop = PIANO_CHG_QC_VOLT;
            p->handback_value = s->req_mv ? s->req_mv : 9000u;
        } else {
            p->handback_prop = PIANO_CHG_PPS;
            p->handback_value = x->sys->pps_taken_word ? x->sys->pps_taken_word : s->req_word;
        }
        p->events |= PIANO_CPS_EV_HANDBACK;
    }
    if (is_fault(s->exit_reason)) s->faults_this_attach++;
    if (s->exit_reason == PIANO_CPS_EXIT_START_FAIL) s->start_fails++;
    const int fast = x->c->fast && x->c->mca;
    if (fast && (s->exit_reason == PIANO_CPS_EXIT_I2C || s->exit_reason == PIANO_CPS_EXIT_OPEN_FAIL ||
                 s->exit_reason == PIANO_CPS_EXIT_ENABLE_FAIL)) {
        s->total_errors++;
        s->consecutive_i2c++;
    } else if (fast && (s->exit_reason == PIANO_CPS_EXIT_BUCK ||
                        (s->exit_reason == PIANO_CPS_EXIT_START_FAIL && !s->errors))) {
        s->total_errors++;
    }
    uint8_t *strikes = guard_strikes(s, s->exit_reason);
    int guard_latched = 0;
    if (x->c->parity && same_source && strikes) {
        if (*strikes < GUARD_STOP_LIMIT) ++*strikes;
        guard_latched = *strikes >= GUARD_STOP_LIMIT;
    }
    const int terminal = fast && (s->total_errors >= PIANO_CPS_ERRORS_MAX ||
        s->consecutive_i2c >= PIANO_CPS_I2C_ERRORS_MAX || s->exit_reason == PIANO_CPS_EXIT_ERRORS ||
        s->exit_reason == PIANO_CPS_EXIT_TAPER || s->exit_reason == PIANO_CPS_EXIT_AUTH_LOST ||
        s->exit_reason == PIANO_CPS_EXIT_PUMP_FAULT || s->exit_reason == PIANO_CPS_EXIT_WATCHDOG ||
        s->exit_reason == PIANO_CPS_EXIT_CELL_OCP || s->exit_reason == PIANO_CPS_EXIT_BUS_HIGH);
    const unsigned latch = x->c->latch_faults && x->c->latch_faults != PIANO_CPS_LATCH_DEFAULT ? x->c->latch_faults :
                           (x->c->mca ? LATCH_MCA_DEFAULT : PIANO_CPS_LATCH_DEFAULT);
    s->req_word = 0; s->prev_req_word = 0; s->req_mv = 0; s->req_ma = 0; s->qc_pulses_want = 0; s->taper_polls = 0;
    s->active_src = PIANO_CPS_SRC_NONE;
    s->mca_authority = s->parallel_managed = s->buck_step = 0;
    s->start_sent = 0; s->busocp_set = 0; s->busocp_ma = 0; s->tries = 0; s->start_tries = 0; s->ocp_strikes = 0;
    s->hold_icl_ma = s->hold_fcc_ma = 0;
    s->ibat_target_ma = s->ibus_target_ma = 0;
    s->derate_ma = ibat_cap_ma(x->c);
    /* chgfast floor: a start that never confirms used to retry at once, cycling the buck input to 0 every ~13 s; two
     * START_FAILs end the pump for this attach (the next attach clears it, piano_cp_decide's attach reset). */
    if (guard_latched || s->exit_reason == PIANO_CPS_EXIT_LOST || s->exit_reason == PIANO_CPS_EXIT_STUCK ||
        (s->exit_reason == PIANO_CPS_EXIT_START_FAIL && s->start_fails >= 2) ||
        (fast ? terminal : s->faults_this_attach >= latch)) {
        set_state(x, PIANO_CPS_LATCHED);
        p->events |= PIANO_CPS_EV_LATCHED;
    } else {
        const uint32_t retry_fault = fast ? RETRY_OTHER_MCA_MS : x->c->mca ? RETRY_FAULT_MCA_MS : RETRY_FAULT_MS;
        const uint32_t retry_taper = x->c->mca ? RETRY_TAPER_MCA_MS : RETRY_TAPER_MS;
        const uint32_t retry_other = x->c->mca ? RETRY_OTHER_MCA_MS : RETRY_OTHER_MS;
        set_state(x, PIANO_CPS_IDLE);
        s->retry_ms = x->now + (is_fault(s->exit_reason) ? retry_fault :
                                s->exit_reason == PIANO_CPS_EXIT_TAPER ? retry_taper :
                                s->exit_reason == PIANO_CPS_EXIT_SLEEP || s->exit_reason == PIANO_CPS_EXIT_DETACH ||
                                s->exit_reason == PIANO_CPS_EXIT_LOAN ? 0 :
                                retry_other);
    }
}

/* end the session: the pump off FIRST, the source only once CHG_EN reads clear */
static void begin_exit(Ctx *x, uint8_t reason, uint32_t faults)
{
    PianoCpState *s = x->s;
    s->exit_reason = reason;
    s->exit_faults = faults;
    x->p->events |= PIANO_CPS_EV_EXIT;
    const int source_requested = s->req_word || s->req_mv || s->qc_pulses_want;
    if (s->start_sent || x->drv->switching || (x->c->mca && source_requested)) {
        set_state(x, PIANO_CPS_STOPPING);
        s->stop_ms = x->now;
        x->p->out.action = PIANO_CP_ACT_STOP;
        x->p->out.stop_reason = reason;
        return;
    }
    finish(x);
}

/* why a running session must end now (0: it may go on) */
static uint8_t stop_reason(Ctx *x, uint32_t *faults)
{
    const PianoCpSys *y = x->sys;
    const struct piano_cp_in *d = x->drv;
    const PianoCpState *s = x->s;
    *faults = 0;
    if (!y->attached) return PIANO_CPS_EXIT_DETACH;
    if (x->c->mca && (s->active_attach != y->attach_seq || s->active_service != y->service_generation))
        return PIANO_CPS_EXIT_DETACH;
    if (y->sleep_pending || !y->awake) return PIANO_CPS_EXIT_SLEEP;
    /* G3: a reverse-VBUS source loan stands the pump down cleanly (a loan is not a fault; it must never strike
     * towards the latch or delay the charging restore). A genuine hardware fault in the same decision is still
     * evaluated first (weekly review 2026-12-02 #1): the driver faults are consumed through takeFaults() either
     * way, so an unconditional loan exit here would swallow the strike, the terminal latch and the fault retry
     * delay. The rows mirrored below are stop_reason's own fault checks (driver gone, watchdog, pump fault, cell
     * OCP, bus high); everything softer (prohibitions, the 80/75 health hold, gauges, the contract) keeps losing
     * to the clean loan, and a loan-only shutdown with none of these present stays completely strike-free. */
    if (y->source_loan && !d->lost && !(d->faults & PIANO_CP_FAULT_KICK_LATE) &&
        !(hard_faults(d) & ~(x->c->fast ? (uint32_t)PIANO_CP_FAULT_BUS : 0u)) &&
        iabs(y->ibat_a_ma) < PIANO_CPS_CELL_OCP_MA && iabs(y->ibat_b_ma) < PIANO_CPS_CELL_OCP_MA &&
        !(d->switching && adc_has(d, PIANO_CP_ADC_VBUS) && y->vbat_max_mv > 0 &&
          (d->adc.vbus_mv >= (int32_t)PIANO_CPS_REQ_MAX_MV ||
           d->adc.vbus_mv > 2 * y->vbat_max_mv + VBUS_REQ_MARGIN_MV)))
        return PIANO_CPS_EXIT_LOAN;
    if (d->lost) return PIANO_CPS_EXIT_LOST;
    if (d->faults & PIANO_CP_FAULT_KICK_LATE) {*faults = d->faults; return PIANO_CPS_EXIT_WATCHDOG;}
    if (hard_faults(d) & ~(x->c->fast ? (uint32_t)PIANO_CP_FAULT_BUS : 0u)) {
        *faults = d->faults;
        return PIANO_CPS_EXIT_PUMP_FAULT;
    }
    if (!d->armed || (d->faults & PIANO_CP_FAULT_UNARMED)) return PIANO_CPS_EXIT_DISARM;
    if (!d->present) return PIANO_CPS_EXIT_LOST;
    if (y->health_hold) return PIANO_CPS_EXIT_HEALTH;
    if (x->c->parity && thermal_limit(y, s) <= 1500u) return PIANO_CPS_EXIT_SAFETY;
    if (x->c->mca && y->safety_stop) return PIANO_CPS_EXIT_SAFETY;
    if (!y->gauges_valid || !y->cells_valid) return PIANO_CPS_EXIT_GAUGE;
    if (dc_floor(y->t_cool_dc) < tbat_exit_min_c(x->c) ||
        (x->c->parity ? y->t_warm_dc >= 550 : dc_ceil(y->t_warm_dc) >= PIANO_CPS_TBAT_EXIT_MAX))
        return PIANO_CPS_EXIT_TBAT;
    if (!y->conn_valid || dc_ceil(y->t_conn_dc) >= PIANO_CPS_CONN_MAX_C) return PIANO_CPS_EXIT_CONN;
    if (iabs(y->ibat_a_ma) >= PIANO_CPS_CELL_OCP_MA || iabs(y->ibat_b_ma) >= PIANO_CPS_CELL_OCP_MA) return PIANO_CPS_EXIT_CELL_OCP;
    if (x->c->parity && y->ibat_a_ma + y->ibat_b_ma > (int32_t)PIANO_CPS_PARITY_IBAT_MAX_MA)
        return PIANO_CPS_EXIT_IBAT_HIGH;
    if (x->c->parity) {
        PianoChargeCpInput ci = {0};
        profile_input(x->c, y, d, s, &ci);
        piano_charge_cp_select_profile(&ci, &x->s->curve);
        if (y->vbat_min_mv < PIANO_CPS_VBAT_MIN_MV || y->vbat_max_mv > cell_fv_mv(s))
            return PIANO_CPS_EXIT_TAPER;
    }
    /* sim (fork B): the gauges' sign checked against the pump: the pump pushing >= 2 A into the cells while they read as a
     * discharge of more than half of it means the pack currents cannot be trusted (an inverted sign hides the per-pack share) */
    if (d->switching && adc_has(d, PIANO_CP_ADC_IBAT) && d->adc.ibat_ma >= 2000 && y->cells_valid &&
        y->ibat_a_ma + y->ibat_b_ma <= -(d->adc.ibat_ma / 2)) return PIANO_CPS_EXIT_GAUGE;
    if (adc_has(d, PIANO_CP_ADC_TDIE) &&
        (x->c->parity ? d->adc.tdie_dc >= 10 * PIANO_CPS_TDIE_EXIT : dc_ceil(d->adc.tdie_dc) >= PIANO_CPS_TDIE_EXIT))
        return PIANO_CPS_EXIT_TDIE;
    if (x->c->fast && (d->faults & PIANO_CP_FAULT_BUS)) {*faults = d->faults; return PIANO_CPS_EXIT_I2C;}
    if (s->state >= PIANO_CPS_OPENING) {
        if (!adc_has(d, PIANO_CP_ADC_TDIE) || !adc_has(d, PIANO_CP_ADC_IBUS) || !adc_has(d, PIANO_CP_ADC_VBUS))
            return PIANO_CPS_EXIT_GAUGE;   /* the pump's own readings are what the loop runs on */
        if (d->adc.vbus_mv < PIANO_CPS_INPUT_LOST_MV) return PIANO_CPS_EXIT_DETACH;   /* the input gone (this pass's reading) */
        if (!d->switching) {*faults = d->faults; return PIANO_CPS_EXIT_PUMP_FAULT;}   /* the pump stopped by itself */
    }
    if (d->switching && adc_has(d, PIANO_CP_ADC_VBUS) && y->vbat_max_mv > 0 &&
        (d->adc.vbus_mv >= (int32_t)PIANO_CPS_REQ_MAX_MV ||
         d->adc.vbus_mv > 2 * y->vbat_max_mv + (x->c->parity ? VBUS_STAGE_MARGIN_MV : VBUS_REQ_MARGIN_MV)))
        return PIANO_CPS_EXIT_BUS_HIGH;
    if (x->c->require_auth && (!y->pd_authenticated || !y->verify_idle)) return PIANO_CPS_EXIT_AUTH_LOST;
    if (!d->mipps_verified && (s->req_ma > PIANO_CP_BUDGET_STANDARD_MA ||
        (x->c->require_auth && s->active_src == PIANO_CPS_SRC_PPS))) return PIANO_CPS_EXIT_AUTH_LOST;
    if (s->active_src == PIANO_CPS_SRC_NONE) return PIANO_CPS_EXIT_CONTRACT;
    if (s->mca_authority) {
        if (!y->mca_ready || (s->req_word && (s->req_mv < y->apdo_min_mv || s->req_mv > y->apdo_max_mv ||
            s->req_ma > y->apdo_ma))) return PIANO_CPS_EXIT_CONTRACT;
        if (s->state >= PIANO_CPS_ENABLING && x->now >= s->pps_confirmed_ms + PIANO_CPS_PPS_EXPIRE_MS)
            return PIANO_CPS_EXIT_CONTRACT;
    } else if (s->state >= PIANO_CPS_ENABLING && s->active_src == PIANO_CPS_SRC_PPS) {
        if (y->contract_valid && !y->contract_pps && !y->volt_pending) return PIANO_CPS_EXIT_CONTRACT;
        if (x->now >= s->contract_ok_ms + START_TIMEOUT_MS) return PIANO_CPS_EXIT_CONTRACT;
        if (x->c->mca && x->now >= s->pps_confirmed_ms + PIANO_CPS_PPS_EXPIRE_MS) return PIANO_CPS_EXIT_CONTRACT;
    } else if (qc_kind(s->active_src) && y->src_kind != s->active_src) {
        return PIANO_CPS_EXIT_CONTRACT;
    }
    if (y->mipps_cleanup_pending) return PIANO_CPS_EXIT_CONTRACT;
    if (s->errors >= PIANO_CPS_ERRORS_MAX || (x->c->fast && s->total_errors >= PIANO_CPS_ERRORS_MAX)) return PIANO_CPS_EXIT_ERRORS;
    return PIANO_CPS_EXIT_NONE;
}

/* the start gates (IDLE -> BUCK_HOLD); 1 when all hold */
static int may_start(Ctx *x)
{
    const PianoCpConfig *c = x->c;
    const PianoCpSys *y = x->sys;
    const struct piano_cp_in *d = x->drv;
    PianoCpState *s = x->s;
    if (x->now < s->retry_ms || (c->parity && !restart_margin(y, s))) return 0;
    if (!d->armed || !d->present || d->lost || d->switching || hard_faults(d)) return 0;
    const uint32_t settle = c->mca ? PIANO_CPS_MCA_WAKE_SETTLE_MS : WAKE_SETTLE_MS;
    if (!y->attached || !y->awake || y->sleep_pending || x->now < s->awake_since_ms + settle) return 0;
    if (y->source_loan) return 0;   /* G3: no pump start while a source loan is admitted or live */
    if (y->health_hold || (c->mca && (y->safety_stop || !d->ctrl2_valid))) return 0;
    if (c->mipps && !d->mipps_done) return 0;      /* MiPPS runs before any pump step */
    if (c->require_auth && (y->src_kind != PIANO_CPS_SRC_PPS || !y->verify_idle ||
                            !y->pd_authenticated || !d->mipps_verified)) return 0;
    const int mca = c->mca && y->mca_entry && y->mca_ready && !y->mca_blocked && d->mipps_done && (c->fast || d->mipps_verified);
    if (!mca && (y->ladder_hold || (c->fast && y->src_kind == PIANO_CPS_SRC_PPS))) return 0;
    if (c->mca && qc_kind(y->src_kind) && (!y->bus_valid || y->vbus_mv < 8000 || y->vbus_mv > 9600)) return 0;
    if (y->mipps_cleanup_pending || y->volt_pending) return 0;
    if (!y->gauges_valid || !y->cells_valid) return 0;
    const unsigned entry = umin(y->soc_entry_max ? y->soc_entry_max : (c->soc_entry_max ? c->soc_entry_max : PIANO_CPS_SOC_ENTRY),
                                PIANO_CPS_SOC_ENTRY);
    if (y->soc_pct < 0 || (unsigned)y->soc_pct >= entry) return 0;
    if (y->vbat_min_mv < PIANO_CPS_VBAT_MIN_MV || y->vbat_max_mv <= 0 || y->vbat_max_mv > start_max_mv(c) ||
        (!c->parity && (y->vbat_max_mv >= start_max_mv(c) - START_HYS_MV || y->vbat_max_mv >= cv_mv(c, s) - CV_ENTER_MV)))
        return 0;
    if (c->parity ? s->cell_zone < PIANO_CPS_PARITY_TBAT_START_MIN : dc_floor(y->t_cool_dc) < tbat_start_min_c(c))
        return 0;
    if (c->parity ? y->t_warm_dc >= 550 : c->mca ? y->t_warm_dc >= 420 :
        dc_ceil(y->t_warm_dc) > PIANO_CPS_TBAT_START_MAX) {
        return 0;
    }
    if (!y->conn_valid || dc_ceil(y->t_conn_dc) >= PIANO_CPS_CONN_MAX_C) return 0;
    if (adc_has(d, PIANO_CP_ADC_TDIE) && dc_ceil(d->adc.tdie_dc) >= PIANO_CPS_TDIE_START_MAX) return 0;
    if (iabs(y->ibat_a_ma) >= PIANO_CPS_CELL_OCP_MA || iabs(y->ibat_b_ma) >= PIANO_CPS_CELL_OCP_MA) return 0;
    if (c->parity && y->ibat_a_ma + y->ibat_b_ma > (int32_t)PIANO_CPS_PARITY_IBAT_MAX_MA) return 0;
    if (!y->contract_valid && !mca) return 0;
    const uint32_t start = piano_cp_start_mv(y->vbat_max_mv);
    if (!start) return 0;
    if (y->src_kind == PIANO_CPS_SRC_PPS) {
        const uint32_t floor = apdo_floor_ma(c);
        const uint32_t headroom = c->fast ? 0 : PIANO_CPS_APDO_HEADROOM_MV;
        if (y->apdo_ma < floor || y->apdo_min_mv > start || y->apdo_max_mv < start + headroom) return 0;
    } else if (qc_kind(y->src_kind)) {
        if (!c->qc3) return 0;
    } else {
        return 0;
    }
    if (start + PIANO_CPS_APDO_HEADROOM_MV > PIANO_CPS_REQ_MAX_MV) return 0;
    const uint32_t target = piano_cp_ibat_target(c, y, d, s, 0, start);
    return c->parity ? y->vbat_max_mv <= cell_fv_mv(s) && target > 1500u : target >= PIANO_CPS_EXIT_IBAT_MA + 500u;
}

/* the bus OCP for the bus target: max(target, live ibus) + 1000, within [1000, 7000], reprogrammed on a step's move.
 * Never slash hardware BUSOCP below live bus current during a sudden thermal/CV target drop before PPS steps down. */
static void busocp(Ctx *x, uint32_t ibus_target)
{
    uint32_t floor = ibus_target;
    if (x->c->mca && adc_has(x->drv, PIANO_CP_ADC_IBUS) && x->drv->adc.ibus_ma > (int32_t)floor)
        floor = (uint32_t)x->drv->adc.ibus_ma;
    uint32_t want = umin(umax(floor + BUSOCP_MARGIN_MA, PIANO_CP_BUSOCP_MIN_MA), PIANO_CP_BUSOCP_MAX_MA);
    want = want / BUSOCP_STEP_MA * BUSOCP_STEP_MA;
    const uint32_t had = x->s->busocp_ma;
    if (x->p->out.action == PIANO_CP_ACT_NONE && (!x->s->busocp_set || (want > had ? want - had : had - want) >= BUSOCP_STEP_MA)) {
        x->p->out.action = PIANO_CP_ACT_SET_BUSOCP;
        x->p->out.busocp_ma = want;
        x->s->busocp_ma = want;
        x->s->busocp_set = 1;
    }
}

/* the die-temperature derate, once per regulation step */
static void derate(Ctx *x)
{
    PianoCpState *s = x->s;
    if (!adc_has(x->drv, PIANO_CP_ADC_TDIE)) return;
    const int32_t t = x->c->parity ? dc_floor(x->drv->adc.tdie_dc) : dc_ceil(x->drv->adc.tdie_dc);
    const uint32_t target = x->c->parity ? s->ibus_target_ma : s->ibat_target_ma;
    const uint32_t ceiling = x->c->parity ? PIANO_CPS_STAGE_IBUS_MA : ibat_cap_ma(x->c);
    if (t >= PIANO_CPS_TDIE_DERATE) {
        const uint32_t from = umin(s->derate_ma, target ? target : s->derate_ma);
        s->derate_ma = from > DERATE_FLOOR_MA + DERATE_STEP_MA ? from - DERATE_STEP_MA : DERATE_FLOOR_MA;
        x->p->events |= PIANO_CPS_EV_DERATE;
    } else if (t < PIANO_CPS_TDIE_RELEASE && s->derate_ma < ceiling) {
        s->derate_ma = umin(s->derate_ma + DERATE_BACK_MA, ceiling);
    }
}

/* one regulation step (CC or CV): 1 when the session goes on */
static const uint16_t kBuckIcl[] = {0, 500, 1500, 2000, 2500};
static const uint16_t kBuckFcc[] = {500, 1000, 2000, 3000, 4000};

static uint32_t parallel_target(Ctx *x, uint32_t target, int cv)
{
    PianoCpState *s = x->s;
    const PianoCpSys *y = x->sys;
    const uint32_t source = source_ibus_budget(y, x->drv, s->req_mv);
    const uint32_t budget = source > SOURCE_HEADROOM_MA ? source - SOURCE_HEADROOM_MA : 0;
    uint32_t applied_fcc = y->buck_icl_set_ma ? y->buck_fcc_set_ma : 0;
    const uint32_t live = y->buck_ibus_valid && y->buck_ibus_ma > 0 ? (uint32_t)y->buck_ibus_ma : 0;
    /* Reserve the pending vote until there is a current observation taken after its ACK. */
    uint32_t buck = y->buck_ibus_valid ? live : y->buck_icl_set_ma;
    if (y->buck_pending || y->buck_icl_set_ma != kBuckIcl[s->buck_step] || y->buck_fcc_set_ma != kBuckFcc[s->buck_step]) {
        buck = umax(buck, kBuckIcl[s->buck_step]);
        if (s->buck_step) applied_fcc = umax(applied_fcc, kBuckFcc[s->buck_step]);
    }
    unsigned want = !cv && y->vbat_max_mv < 4480 && (target >= 9000 || x->c->full_charge) ?
        (target > 10000 && source > 5200 ? 4 : target > 8000 && source > 4200 ? 3 :
         target > 5000 && source > 2700 ? 2 : target >= 3500 && source >= 2000 ? 1 : 0) : 0;
    /* Wired rows with a parallel vote allow at most 3500 mA PMIC FCC. */
    if (x->c->parity && s->skin_stage) want = umin(want, 3);
    uint32_t stage = umin(target > applied_fcc ? (target - applied_fcc) / 2 : 0,
                          budget > buck ? budget - buck : 0);
    if (s->buck_step > want) s->buck_step = (uint8_t)want;
    if (s->buck_step < want && !y->buck_pending && y->buck_icl_set_ma == kBuckIcl[s->buck_step] &&
        y->buck_fcc_set_ma == kBuckFcc[s->buck_step]) {
        const unsigned next = s->buck_step + 1;
        const uint32_t share = umax(kBuckIcl[next], live);
        const uint32_t next_stage = umin((target - kBuckFcc[next]) / 2, budget > share ? budget - share : 0);
        stage = umin(stage, next_stage);
        if (x->drv->adc.ibus_ma <= (int32_t)umin(next_stage, PIANO_CPS_STAGE_IBUS_MA)) s->buck_step++;
    }
    return stage;
}

static void request_error(Ctx *x)
{
    x->s->errors++;
    if (x->c->fast) x->s->total_errors++;
    x->p->events |= PIANO_CPS_EV_ERROR;
}

/* If the pause vote fails, allow the guarded handback at the existing 500 mA barrier. */
static uint32_t stop_buck_icl(const PianoCpState *s, uint64_t now)
{
    return now >= s->stop_ms + BUCK_PAUSE_TIMEOUT_MS ? 500u : 0u;
}

static int regulate(Ctx *x, int cv)
{
    PianoCpState *s = x->s;
    const PianoCpSys *y = x->sys;
    const struct piano_cp_in *d = x->drv;
    derate(x);
    uint32_t target = piano_cp_ibat_target(x->c, y, d, s, 1, s->req_mv);
    if (cv) {
        /* the taper: the bus target comes down while the higher pack sits at the limit */
        const uint32_t was = s->ibat_target_ma ? s->ibat_target_ma : target;
        if (y->vbat_max_mv >= cv_mv(x->c, s) - CV_HOLD_MV) target = umin(target, was > CV_STEP_MA * 2 ? was - CV_STEP_MA * 2 : 0);
        else target = umin(target, was);
    }
    if (x->c->parity) {
        /* the stock taper end: the higher pack at the CV limit and the measured battery current under 3000 mA for three
         * consecutive polls (xiaomi_mca.c: the last profile row, vbat >= CV - 13 mV, ibat < 3000 mA, > 3 samples) */
        const int at_cv = y->vbat_max_mv >= cv_mv(x->c, s) - CV_HOLD_MV;
        const int32_t ibat = adc_has(d, PIANO_CP_ADC_IBAT) ? d->adc.ibat_ma : y->ibat_a_ma + y->ibat_b_ma;
        if (at_cv && ibat >= 0 && ibat < PIANO_CPS_PARITY_TAPER_IBAT_MA) {
            if (++s->taper_polls >= PIANO_CPS_TAPER_POLLS) {begin_exit(x, PIANO_CPS_EXIT_TAPER, 0); return 0;}
        } else {
            s->taper_polls = 0;
        }
    } else if (target <= PIANO_CPS_EXIT_IBAT_MA) {begin_exit(x, PIANO_CPS_EXIT_TAPER, 0); return 0;}
    const uint32_t stage = s->parallel_managed ? parallel_target(x, target, cv) :
                           umin(target / 2u, source_ibus_budget(y, d, s->req_mv));
    const uint32_t ibus_target = umin(stage, x->c->parity ? s->derate_ma : PIANO_CPS_STAGE_IBUS_MA);
    s->ibat_target_ma = target;
    s->ibus_target_ma = ibus_target;
    x->p->ibat_target_ma = target;
    x->p->ibus_target_ma = ibus_target;
    busocp(x, ibus_target);
    /* one pack well above its share, two polls in a row */
    const int32_t share = (int32_t)(target / 2u) + CELL_SOFT_MARGIN_MA;
    if (iabs(y->ibat_a_ma) > share || iabs(y->ibat_b_ma) > share) {   /* sim (fork B): the magnitude, whatever the gauges' sign */
        if (++s->ocp_strikes >= CELL_SOFT_STRIKES) {begin_exit(x, PIANO_CPS_EXIT_CELL_OCP, 0); return 0;}
    } else {
        s->ocp_strikes = 0;
    }
    if (s->active_src != y->src_kind) return 1;   /* the active protocol is retained during an observation gap */
    if (s->mca_authority && y->mca_blocked) return 1;
    if (y->volt_pending) {
        if (x->now >= s->request_ms + VOLT_PENDING_MS) {request_error(x); s->request_ms = x->now;}
        return 1;
    }
    const int32_t ibus = d->adc.ibus_ma, vbus = d->adc.vbus_mv;
    const int32_t ibat = y->ibat_a_ma + y->ibat_b_ma;
    const int32_t t = (int32_t)ibus_target;
    const int32_t band = x->c->fast && s->active_src == PIANO_CPS_SRC_QC3B ? 2000 : REG_BAND_BELOW_MA;
    s->consecutive_i2c = 0;
    /* sim (fork B): above the stage window step down by the excess (at least one step); never step up within 100 mV of it */
    const int32_t window = 2 * y->vbat_max_mv + VBUS_STAGE_MARGIN_MV;
    if (qc_kind(s->active_src) && vbus > (int32_t)ceiling_mv(x)) {
        step(x, -1, 1);
    } else if (vbus > window) {
        unsigned n = (unsigned)((vbus - window) / (int32_t)REG_STEP_MV) + 1u;
        n = n > REG_DOWN_MAX_MV / REG_STEP_MV ? REG_DOWN_MAX_MV / REG_STEP_MV : n;
        step(x, -1, n);
    } else if (ibus > t + REG_WELL_ABOVE_MA || ibus > (int32_t)PIANO_CPS_STAGE_IBUS_MA) {
        unsigned n = (unsigned)((ibus - t) / REG_IBUS_PER_STEP_MA);
        n = n < 1u ? 1u : n > REG_DOWN_MAX_MV / REG_STEP_MV ? REG_DOWN_MAX_MV / REG_STEP_MV : n;
        step(x, -1, n);
    } else if (ibus > t + REG_ABOVE_MA || ibat > (int32_t)target + (x->c->parity ? 0 : REG_WELL_ABOVE_MA)) step(x, -1, 1);
    else if (ibus < t - band && (!x->c->parity || ibat <= (int32_t)target - IBAT_HEADROOM_MA) &&
             vbus < window - 100 && !(cv && y->vbat_max_mv >= cv_mv(x->c, s) - CV_HOLD_MV)) {
        unsigned n = 1u;
        if (x->c->mca && !cv && t - ibus > 400) {
            n = (unsigned)(t - ibus) / (REG_IBUS_PER_STEP_MA * 2u);
            if (n < 1u) n = 1u;
            if (n > 5u) n = 5u;
            while (n > 1u && vbus + (int32_t)(n * REG_STEP_MV) >= window - 100) n--;
        }
        step(x, +1, n);
    }
    return 1;
}

/* charge/mipps2 ladder: whether an idle session would start now (the start gates on a copy of the state, nothing planned): the
 * buck then holds its 9 V request, so the pump goes first from a confirmed 5 V, as the Ubuntu port's policy pass tries cp_try_start
 * before apply_policy (xiaomi_mca.c v1.4.0 L5280-5282) */
int piano_cp_may_start(const PianoCpConfig *c, const PianoCpSys *sys, const struct piano_cp_in *drv, const PianoCpState *st)
{
    if (!c || !sys || !drv || !st || st->state != PIANO_CPS_IDLE) return 0;
    PianoCpState copy = *st;
    if (c->parity) {sample_cell_zone(sys, &copy); sample_skin(sys, &copy);}
    PianoCpPlan plan;
    zero(&plan, sizeof plan);
    Ctx x = {c, sys, drv, &copy, &plan, sys->now_ms};
    return may_start(&x);
}

void piano_cp_decide(const PianoCpConfig *c, const PianoCpSys *sys, const struct piano_cp_in *drv, PianoCpState *s,
                     PianoCpPlan *p)
{
    zero(p, sizeof *p);
    Ctx x = {c, sys, drv, s, p, sys->now_ms};
    const uint64_t now = sys->now_ms;
    if (c->parity) {sample_cell_zone(sys, s); sample_skin(sys, s);}
    /* a new attach clears the latch and the fault count */
    if (!s->attach_known || sys->attach_seq != s->attach_seq) {
        const int was_latched = s->state == PIANO_CPS_LATCHED;
        s->attach_known = 1;
        s->attach_seq = sys->attach_seq;
        s->faults_this_attach = s->total_errors = s->consecutive_i2c = 0;
        s->start_fails = 0;
        s->connector_stops = s->battery_temp_stops = s->battery_current_stops = s->safety_stops = 0;
        s->retry_ms = 0;
        if (was_latched && !drv->lost) {set_state(&x, PIANO_CPS_IDLE); p->events |= PIANO_CPS_EV_UNLATCHED;}
    }
    if (sys->awake && !sys->sleep_pending) {
        if (!s->was_awake) {s->was_awake = 1; s->awake_since_ms = now;}
    } else {
        s->was_awake = 0;
    }

    if (sys->src_kind == PIANO_CPS_SRC_PPS && sys->contract_valid && sys->contract_pps) s->contract_ok_ms = now;
    if (c->mca && s->active_src == PIANO_CPS_SRC_PPS && s->state >= PIANO_CPS_ENABLING && s->state <= PIANO_CPS_CV &&
        (s->mca_authority || (sys->contract_valid && sys->contract_pps)) && sys->pps_ack_ms > s->pps_confirmed_ms) {
        int confirmed = pps_response(&x, 1200);
        if (!confirmed && s->mca_authority && (s->state == PIANO_CPS_CC || s->state == PIANO_CPS_CV) &&
            s->prev_req_word && sys->pps_taken_word == s->prev_req_word && sys->bus_valid &&
            sys->mca_ready && !sys->mca_blocked && sys->pps_bus_ms >= sys->pps_ack_ms) {
            const int32_t prev_mv = (int32_t)((s->prev_req_word >> 16) * 20u);
            confirmed = sys->vbus_mv >= prev_mv - 1200 && sys->vbus_mv <= prev_mv + START_BUS_ABOVE_MV;
        }
        if (confirmed) s->pps_confirmed_ms = sys->pps_ack_ms;
    }
    uint32_t faults = 0;
    if (in_session(s->state)) {
        const uint8_t why = stop_reason(&x, &faults);
        if (why) begin_exit(&x, why, faults);
    }

    switch (s->state) {
    case PIANO_CPS_IDLE:
        if (p->events & PIANO_CPS_EV_EXIT) break;
        if (drv->switching && drv->present && !drv->lost) {
            /* nothing of ours runs, yet the pump reads on: off, and hold the source (no sleep) until it reads clear */
            p->out.action = PIANO_CP_ACT_STOP;
            p->out.stop_reason = PIANO_CPS_EXIT_STUCK;
            p->events |= PIANO_CPS_EV_STUCK;
            break;
        }
        if (drv->lost) {set_state(&x, PIANO_CPS_LATCHED); p->events |= PIANO_CPS_EV_LATCHED; break;}
        if (may_start(&x)) {
            set_state(&x, PIANO_CPS_BUCK_HOLD);
            s->errors = 0; s->tries = 0; s->start_tries = 0; s->ocp_strikes = 0; s->start_sent = 0;
            s->hold_icl_ma = sys->buck_icl_set_ma;   /* the input row (5 V or fixed 9 V) the buck holds until the word is ACKed */
            s->hold_fcc_ma = sys->buck_fcc_set_ma;
            s->req_word = 0; s->prev_req_word = 0; s->req_mv = 0; s->qc_pulses_want = 0; s->exit_reason = 0; s->exit_faults = 0;
            s->active_src = sys->src_kind;
            s->active_attach = sys->attach_seq;
            s->active_service = sys->service_generation;
            s->mca_authority = c->mca && sys->mca_entry && (c->fast || !sys->contract_valid);
            s->parallel_managed = c->mca && c->fast && sys->src_kind == PIANO_CPS_SRC_PPS;
            s->qc_stalls = s->buck_step = 0;
            s->pps_confirmed_ms = s->pps_sent_ms = 0;
            s->derate_ma = c->parity ? PIANO_CPS_STAGE_IBUS_MA : ibat_cap_ma(c);
            if (c->parity && c->mca) {
                const uint32_t budget = source_ibus_budget(sys, drv, piano_cp_start_mv(sys->vbat_max_mv));
                const uint32_t reserve = 500u + SOURCE_HEADROOM_MA;
                s->busocp_set = 0;
                busocp(&x, umin(PIANO_CPS_STAGE_IBUS_MA, budget > reserve ? budget - reserve : 0));
            }
            s->sessions++;
            p->events |= PIANO_CPS_EV_START;
        }
        break;
    case PIANO_CPS_BUCK_HOLD:
        if ((s->parallel_managed ? sys->buck_icl_set_ma == 0 : sys->buck_icl_set_ma && sys->buck_icl_set_ma <= 500u) &&
            sys->buck_fcc_set_ma && sys->buck_fcc_set_ma <= 500u &&
            !sys->buck_pending && (!c->mca || sys->buck_readback)) {
            set_state(&x, PIANO_CPS_SET_START);
            s->request_ms = 0;
        } else if (now >= s->state_ms + BUCK_HOLD_MS) {
            begin_exit(&x, PIANO_CPS_EXIT_BUCK, 0);
        }
        break;
    case PIANO_CPS_SET_START: {
        const uint32_t start = piano_cp_start_mv(sys->vbat_max_mv);
        if (s->active_src == PIANO_CPS_SRC_PPS) {
            if (!s->request_ms) {
                if (!start || start + (c->fast ? 0 : PIANO_CPS_APDO_HEADROOM_MV) > sys->apdo_max_mv ||
                    (s->mca_authority && start < sys->apdo_min_mv) || !ask_pps(&x, umax(start, sys->apdo_min_mv), 0)) {
                    if (volt_free(&x)) begin_exit(&x, PIANO_CPS_EXIT_CONTRACT, 0);   /* the start is outside what may be asked */
                }
                if (c->mca && s->state == PIANO_CPS_SET_START && now >= s->state_ms + START_TRIES * START_TIMEOUT_MS)
                    begin_exit(&x, PIANO_CPS_EXIT_START_FAIL, 0);
                break;
            }
            const int contract = sys->contract_valid && sys->contract_pps &&
                                 iabs((int32_t)sys->contract_mv - (int32_t)s->req_mv) <= START_CONTRACT_MV;
            if ((s->mca_authority || contract) && pps_response(&x, START_BUS_BELOW_MV)) {
                s->pps_confirmed_ms = sys->pps_ack_ms;
                set_state(&x, PIANO_CPS_ENABLING);
                break;
            }
            if (now >= s->request_ms + START_TIMEOUT_MS) {
                request_error(&x);
                if (++s->start_tries >= START_TRIES) {begin_exit(&x, PIANO_CPS_EXIT_START_FAIL, 0); break;}
                if (volt_free(&x)) s->request_ms = 0;   /* ask once more */
                else s->request_ms = now;              /* still not answered: one more wait, then the end */
            }
        } else if (qc_kind(s->active_src) && sys->src_kind == s->active_src) {
            const int32_t mv = qc_measured_mv(&x);
            const int32_t goal = (int32_t)umin(start, ceiling_mv(&x));
            const int32_t step_mv = (int32_t)qc_step_mv(s->active_src);
            if (mv >= (int32_t)PIANO_CPS_REQ_MIN_MV && !sys->volt_pending) {
                const int32_t delta = goal - mv;
                /* Round up the lower edge when the next pulse fits the class ceiling. */
                const int up = delta > 0 && mv + step_mv <= (int32_t)ceiling_mv(&x);
                const int down = delta <= -step_mv || mv > (int32_t)ceiling_mv(&x);
                if (!up && !down && delta < step_mv) {
                    s->req_mv = (uint32_t)mv;
                    set_state(&x, PIANO_CPS_ENABLING);
                    break;
                }
                if ((up || down) && now >= s->request_ms + OPEN_STEP_MS) {
                    if (s->req_mv && (up ? mv < (int32_t)s->req_mv - step_mv / 2 :
                                           mv > (int32_t)s->req_mv + step_mv / 2)) ++s->qc_stalls;
                    else s->qc_stalls = 0;
                    (void)ask_pulse(&x, up);
                }
            }
            if (s->qc_stalls >= QC_ALIGN_STALL_MAX || now >= s->state_ms + QC_ALIGN_TIMEOUT_MS) {
                x.p->out.req_valid &= ~PIANO_CPS_REQ_QC_PULSE;
                begin_exit(&x, PIANO_CPS_EXIT_START_FAIL, 0);
            }
        } else {
            begin_exit(&x, PIANO_CPS_EXIT_CONTRACT, 0);
        }
        break;
    }
    case PIANO_CPS_ENABLING:
        if (!s->start_sent) {
            if (s->mca_authority && !pps_response(&x, START_BUS_BELOW_MV)) {
                if (now >= s->state_ms + START_TIMEOUT_MS) begin_exit(&x, PIANO_CPS_EXIT_CONTRACT, 0);
                break;
            }
            if (qc_kind(s->active_src)) {
                const int32_t mv = qc_measured_mv(&x);
                if (mv < (int32_t)PIANO_CPS_REQ_MIN_MV ||
                    iabs(mv - (int32_t)s->req_mv) >= (int32_t)qc_step_mv(s->active_src) ||
                    mv > (int32_t)ceiling_mv(&x)) {
                    if (now >= s->state_ms + START_TIMEOUT_MS) begin_exit(&x, PIANO_CPS_EXIT_START_FAIL, 0);
                    break;
                }
            }
            p->out.action = PIANO_CP_ACT_START;
            if (!c->parity || !c->mca) s->busocp_ma = PIANO_CP_BUSOCP_START_MA;
            p->out.busocp_ma = s->busocp_ma;
            s->busocp_set = 1;
            s->start_sent = 1;
            s->state_ms = now;
            break;
        }
        if (drv->switching && (!c->mca || (drv->ctrl2_valid && drv->stat_valid))) {
            set_state(&x, PIANO_CPS_OPENING);
            s->next_ms = now + OPEN_FIRST_MS;
            s->tries = 0;
            p->events |= PIANO_CPS_EV_ENABLED;
        } else if (now >= s->state_ms + ENABLE_TIMEOUT_MS) {
            s->errors++;
            begin_exit(&x, PIANO_CPS_EXIT_ENABLE_FAIL, drv->faults);
        }
        break;
    case PIANO_CPS_OPENING:
        if (now < s->next_ms) break;
        if (drv->adc.ibus_ma > OPEN_IBUS_MA) {
            set_state(&x, PIANO_CPS_CC);
            s->next_ms = now + (c->mca ? CC_MCA_MS : CC_MS);
            p->events |= PIANO_CPS_EV_OPENED;
            break;
        }
        if (s->tries >= OPEN_TRIES) {begin_exit(&x, PIANO_CPS_EXIT_OPEN_FAIL, 0); break;}
        if (sys->volt_pending) {
            if (now >= s->request_ms + VOLT_PENDING_MS) {request_error(&x); s->request_ms = now;}
            break;
        }
        if (!up_confirmed(&x)) {
            /* the previous step is not confirmed: no further one; a step that stays unconfirmed counts as an error */
            p->events |= PIANO_CPS_EV_UNCONFIRMED;
            if (now >= s->request_ms + VOLT_PENDING_MS) {request_error(&x); s->request_ms = now;}
            s->next_ms = now + OPEN_STEP_MS;
            break;
        }
        if (qc_kind(s->active_src)) {
            if (!ask_pulse(&x, 1)) {begin_exit(&x, PIANO_CPS_EXIT_OPEN_FAIL, 0); break;}
        } else if (!ask_pps(&x, s->req_mv + OPEN_STEP_MV, 0)) {
            if (volt_free(&x)) {begin_exit(&x, PIANO_CPS_EXIT_OPEN_FAIL, 0); break;}
        }
        s->tries++;
        s->next_ms = now + OPEN_STEP_MS;
        break;
    case PIANO_CPS_CC:
        if (now < s->next_ms) break;
        s->next_ms = now + (c->mca ? CC_MCA_MS : CC_MS);
        if (sys->vbat_max_mv >= cv_mv(c, s) - CV_ENTER_MV) {
            s->buck_step = 0;
            set_state(&x, PIANO_CPS_CV);
            s->next_ms = now + CV_MS;
            p->events |= PIANO_CPS_EV_CV;
        } else (void)regulate(&x, 0);
        break;
    case PIANO_CPS_CV:
        if (s->parallel_managed && (sys->buck_pending || !sys->buck_readback || sys->buck_icl_set_ma || sys->buck_fcc_set_ma != 500)) {
            if (now >= s->state_ms + BUCK_HOLD_MS) begin_exit(&x, PIANO_CPS_EXIT_BUCK, 0);
            break;
        }
        if (now < s->next_ms) break;
        s->next_ms = now + CV_MS;
        (void)regulate(&x, 1);
        break;
    case PIANO_CPS_STOPPING:
        if (c->mca) {
            const int proved = drv->stop_proven && drv->ctrl2_valid && !drv->switching;
            if ((drv->faults & PIANO_CP_FAULT_STOP_STUCK) || (!proved && now >= s->stop_ms + STOP_STUCK_MS)) {
                if (s->exit_reason != PIANO_CPS_EXIT_STUCK) p->events |= PIANO_CPS_EV_STUCK;
                s->exit_reason = PIANO_CPS_EXIT_STUCK;
                s->exit_faults |= PIANO_CP_FAULT_STOP_STUCK;
            }
            const int buck_safe = !s->parallel_managed || (!sys->attached && !sys->physical_sink) || s->active_attach != sys->attach_seq ||
                                  s->active_service != sys->service_generation ||
                                  (!sys->buck_pending && sys->buck_readback && sys->buck_icl_set_ma <= stop_buck_icl(s, now) &&
                                   sys->buck_fcc_set_ma && sys->buck_fcc_set_ma <= 500);
            if (proved && buck_safe && now >= s->stop_ms + PIANO_CP_GUARD_MS) finish(&x);
            else if (!proved && p->out.action == PIANO_CP_ACT_NONE && now >= s->state_ms + STOP_RESEND_MS) {
                p->out.action = PIANO_CP_ACT_STOP;
                p->out.stop_reason = s->exit_reason;
                s->state_ms = now;
            }
            break;
        }
        if (!(drv->faults & PIANO_CP_FAULT_STOP_STUCK) && !drv->switching && now >= s->stop_ms + STOP_GUARD_MS) {finish(&x); break;}
        if ((drv->faults & PIANO_CP_FAULT_STOP_STUCK) || now >= s->stop_ms + STOP_STUCK_MS) {
            /* the driver's guard stops it again; the source is handed back all the same, the pump latched off this attach */
            p->events |= PIANO_CPS_EV_STUCK;
            s->exit_reason = PIANO_CPS_EXIT_STUCK;
            p->out.action = PIANO_CP_ACT_STOP;
            p->out.stop_reason = PIANO_CPS_EXIT_STUCK;
            finish(&x);
            break;
        }
        if (p->out.action == PIANO_CP_ACT_NONE && now >= s->state_ms + STOP_RESEND_MS) {
            p->out.action = PIANO_CP_ACT_STOP;
            p->out.stop_reason = s->exit_reason;
            s->state_ms = now;
        }
        break;
    case PIANO_CPS_LATCHED:
        if (drv->switching && drv->present) {p->out.action = PIANO_CP_ACT_STOP; p->out.stop_reason = PIANO_CPS_EXIT_STUCK;}
        break;
    default:
        set_state(&x, PIANO_CPS_IDLE);
        break;
    }

    /* A regulation request also renews PPS. On-band, resend the exact word after four seconds.
     * An unconfirmed request gets a bounded retry and cannot extend the MCA response lease. */
    if (c->mca && s->active_src == PIANO_CPS_SRC_PPS && (s->state == PIANO_CPS_CC || s->state == PIANO_CPS_CV) &&
        !(p->out.req_valid & PIANO_CP_REQ_PPS) && now >= s->pps_sent_ms + VOLT_PENDING_MS) {
        const uint64_t ack = s->pps_confirmed_ms;
        if (ack < s->pps_sent_ms || now >= ack + PIANO_CPS_PPS_REFRESH_MS) {
            /* chgalign B2: a renewal never asks above the budget now in force. With the post-start re-read gone 0/absent
             * the cap is back at 5000 while the word still carries 6000: ask_pps would refuse a renew above the cap and
             * the 6 A word would sit un-renewed. Clamped, the word steps back to the standard current. */
            const uint32_t cap = source_ibus_budget(x.sys, x.drv, s->req_mv);
            (void)ask_pps(&x, s->req_mv, s->req_ma > cap ? cap : s->req_ma);
        }
    }
    p->state = s->state;
    p->mca_authority = s->mca_authority && s->state >= PIANO_CPS_ENABLING && s->state <= PIANO_CPS_CV;
    p->owns_volt = (uint8_t)(in_session(s->state) || s->state == PIANO_CPS_STOPPING);
    if (p->owns_volt) {
        p->out.req_valid |= PIANO_CP_REQ_BUCK;
        const unsigned gear = s->state == PIANO_CPS_CC ? s->buck_step : 0;
        /* The legacy profile keeps its buck input during the PPS handshake. Stock parity keeps the zero vote through opening. */
        const int hold = !c->parity && s->parallel_managed && s->state == PIANO_CPS_SET_START && s->active_src == PIANO_CPS_SRC_PPS &&
                         s->hold_icl_ma;
        p->out.buck_icl_ma = !s->parallel_managed ? 500u : s->state == PIANO_CPS_STOPPING ?
                             stop_buck_icl(s, now) : hold ? s->hold_icl_ma : kBuckIcl[gear];
        p->out.buck_fcc_ma = s->parallel_managed ? (hold && s->hold_fcc_ma ? s->hold_fcc_ma : kBuckFcc[gear]) : 500u;
    }
    if (!p->ibat_target_ma) {p->ibat_target_ma = s->ibat_target_ma; p->ibus_target_ma = s->ibus_target_ma;}
    p->exit_reason = s->exit_reason;
    p->exit_faults = s->exit_faults;
    p->latched = s->state == PIANO_CPS_LATCHED;
    p->sleep_ready = (uint8_t)(!p->owns_volt && !p->handback && !(drv->present && drv->switching) &&
                               p->out.action != PIANO_CP_ACT_START);
}
