/**
 * @file src/device/gnss_arbiter.c
 * @brief Reconciliation of FSM and command demands for GNSS power.
 *
 * The app task runs this arbiter when applying FSM effects. It combines retained FSM demand
 * with current command demand. A rejected request can be retried on the next pass. The modem
 * owns actual GNSS power and fix acquisition.
 */
#include "device/device.h"
#include "ivts_core/fsm/fsm.h"
#include "modem/modem.h"

/* The app task owns demand and cache validity. An accepted shutdown can clear modem demand independently. */
static bool s_fsm_requests_gnss; /**< GNSS demand retained from the latest FSM actions. */
static bool s_modem_requests_gnss; /**< Last GNSS power request accepted by the modem queue. */
static bool s_modem_request_known = true; /**< The cached request is valid until a modem shutdown is accepted. */
static uint32_t s_driving_period_ms; /**< Driving GNSS poll demand; zero restores the slow period. */

void app_gnss_arbiter_invalidate(void) { s_modem_request_known = false; }

void app_gnss_arbiter_set_period(bool driving)
{
    uint32_t period_ms = driving ? app_device_config()->tracking_interval_ms : 0u;
    if (period_ms != s_driving_period_ms && modem_set_gnss_period(period_ms) == IVTS_OK)
    {
        s_driving_period_ms = period_ms;
    }
}

void app_gnss_arbiter_apply(uint32_t actions, bool command_requests_gnss)
{
    if (actions & IVTS_ACT_GNSS_ON)
    {
        s_fsm_requests_gnss = true;
    }
    if (actions & IVTS_ACT_GNSS_OFF)
    {
        s_fsm_requests_gnss = false;
    }
    bool wanted = s_fsm_requests_gnss || command_requests_gnss;
    if ((!s_modem_request_known || wanted != s_modem_requests_gnss) && modem_set_gnss(wanted) == IVTS_OK)
    {
        s_modem_requests_gnss = wanted;
        s_modem_request_known = true;
    }
}
