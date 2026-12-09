/**
 * @file axes_obd_fixture.c
 * @brief Host checks for ignition derived from the OBD Bluetooth, ELM327 and ECU state.
 */
#include <assert.h>
#include "ivts_core/fsm/axes.h"

static const ivts_axes_cfg_t k_cfg = {.on_hold_ms = 1500u, .off_hold_ms = 5000u};

/** @brief The first decided observation applies immediately; undecided ones never start a transition. */
static void first_reading(void)
{
    ivts_axes_t a;
    ivts_axes_init(&a);
    assert(!ivts_axes_on_obd(&a, &k_cfg, false, false, IVTS_ECU_UNKNOWN, 100u));
    assert(!ivts_axes_on_obd(&a, &k_cfg, true, false, IVTS_ECU_UNKNOWN, 200u));
    assert(!ivts_axes_on_obd(&a, &k_cfg, true, true, IVTS_ECU_UNKNOWN, 300u));
    assert(a.ign == IVTS_IGN_UNKNOWN);
    assert(ivts_axes_on_obd(&a, &k_cfg, false, false, IVTS_ECU_DISCONNECTED, 400u) && a.ign == IVTS_IGN_OFF);

    ivts_axes_init(&a);
    assert(ivts_axes_on_obd(&a, &k_cfg, true, true, IVTS_ECU_LIVE, 400u) && a.ign == IVTS_IGN_ON);
}

/** @brief ON needs a connected link, a ready adapter and a live ECU, held for the ON interval. */
static void on_requires_live_ecu(void)
{
    ivts_axes_t a;
    ivts_axes_init(&a);
    assert(ivts_axes_on_obd(&a, &k_cfg, false, false, IVTS_ECU_DISCONNECTED, 0u));
    assert(!ivts_axes_on_obd(&a, &k_cfg, true, false, IVTS_ECU_UNKNOWN, 1000u)); /* Connected only. */
    assert(!ivts_axes_on_obd(&a, &k_cfg, true, true, IVTS_ECU_UNKNOWN, 1100u)); /* ELM ready only. */
    assert(a.ign == IVTS_IGN_OFF);
    assert(!ivts_axes_on_obd(&a, &k_cfg, true, true, IVTS_ECU_LIVE, 2000u));
    assert(!ivts_axes_on_obd(&a, &k_cfg, true, true, IVTS_ECU_LIVE, 3499u));
    assert(ivts_axes_on_obd(&a, &k_cfg, true, true, IVTS_ECU_LIVE, 3500u) && a.ign == IVTS_IGN_ON);
    assert(!ivts_axes_on_obd(&a, &k_cfg, true, true, IVTS_ECU_LIVE, 3600u));
}

/** @brief Each OFF cause clears ignition after the OFF interval; a return of the ECU cancels it. */
static void off_causes_are_debounced(void)
{
    ivts_ecu_state_t causes[] = {IVTS_ECU_STOPPED, IVTS_ECU_NO_DATA};
    for (unsigned i = 0; i < 2u; i++)
    {
        ivts_axes_t a;
        ivts_axes_init(&a);
        assert(ivts_axes_on_obd(&a, &k_cfg, true, true, IVTS_ECU_LIVE, 0u));
        assert(!ivts_axes_on_obd(&a, &k_cfg, true, true, causes[i], 1000u));
        assert(!ivts_axes_on_obd(&a, &k_cfg, true, true, causes[i], 5999u));
        assert(ivts_axes_on_obd(&a, &k_cfg, true, true, causes[i], 6000u) && a.ign == IVTS_IGN_OFF);
    }

    ivts_axes_t a;
    ivts_axes_init(&a);
    assert(ivts_axes_on_obd(&a, &k_cfg, true, true, IVTS_ECU_LIVE, 0u));
    assert(!ivts_axes_on_obd(&a, &k_cfg, false, false, IVTS_ECU_DISCONNECTED, 1000u));
    assert(!ivts_axes_on_obd(&a, &k_cfg, true, true, IVTS_ECU_LIVE, 3000u)); /* Link recovered in time. */
    assert(!ivts_axes_on_obd(&a, &k_cfg, true, true, IVTS_ECU_LIVE, 9000u) && a.ign == IVTS_IGN_ON);

    assert(!ivts_axes_on_obd(&a, &k_cfg, false, false, IVTS_ECU_DISCONNECTED, 10000u));
    assert(ivts_axes_on_obd(&a, &k_cfg, false, false, IVTS_ECU_DISCONNECTED, 15000u) && a.ign == IVTS_IGN_OFF);
}

/** @brief An undecided observation neither cancels nor advances a pending change on its own. */
static void undecided_keeps_pending_candidate(void)
{
    ivts_axes_t a;
    ivts_axes_init(&a);
    assert(ivts_axes_on_obd(&a, &k_cfg, true, true, IVTS_ECU_LIVE, 0u));
    assert(!ivts_axes_on_obd(&a, &k_cfg, false, false, IVTS_ECU_DISCONNECTED, 1000u)); /* OFF pending. */
    assert(!ivts_axes_on_obd(&a, &k_cfg, true, false, IVTS_ECU_UNKNOWN, 3000u)); /* Reconnecting: undecided. */
    assert(a.ign == IVTS_IGN_ON);
    assert(ivts_axes_on_obd(&a, &k_cfg, true, false, IVTS_ECU_UNKNOWN, 6000u) && a.ign == IVTS_IGN_OFF);
}

int main(void)
{
    first_reading();
    on_requires_live_ecu();
    off_causes_are_debounced();
    undecided_keeps_pending_candidate();
    return 0;
}
