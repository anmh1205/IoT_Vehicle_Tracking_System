/** @file setup_button_fixture.c
 * @brief Exercise GPIO0 debounce and actual board sleep/wake code with an isolated SDK boundary.
 */
#include <assert.h>
#include <string.h>
#include "board_internal.h"
#include "board/board_hw.h"
#include "power/power.h"
#include "driver/gpio.h"
#include "driver/rtc_io.h"
#include "esp_sleep.h"

static uint64_t s_now;
static int s_level = 1;
static uint32_t s_causes;
static unsigned s_input_configs, s_arms, s_light_entries, s_deep_entries, s_restores;
static bool s_fail_arm, s_press_at_arm, s_timer_wake, s_hold_on_wake;

uint64_t board_uptime_ms(void) { return s_now; }
const char *esp_err_to_name(esp_err_t error)
{
    (void)error;
    return "fixture";
}
bool board_imu_ok(void) { return false; }
bool board_task_pause_imu(uint32_t *seq)
{
    *seq = 0u;
    return true;
}
void board_task_resume_imu(void) {}
bool board_task_imu_is_pending(void) { return false; }
esp_err_t gpio_config(const gpio_config_t *config)
{
    assert(config->pin_bit_mask == (1ULL << BOARD_PIN_SETUP_BUTTON));
    assert(config->mode == GPIO_MODE_INPUT && config->pull_up_en == GPIO_PULLUP_ENABLE);
    assert(config->pull_down_en == GPIO_PULLDOWN_DISABLE && config->intr_type == GPIO_INTR_DISABLE);
    s_input_configs++;
    return ESP_OK;
}
int gpio_get_level(gpio_num_t pin)
{
    assert(pin == BOARD_PIN_SETUP_BUTTON);
    return s_level;
}
esp_err_t rtc_gpio_deinit(gpio_num_t pin)
{
    assert(pin == BOARD_PIN_SETUP_BUTTON);
    return ESP_OK;
}
esp_err_t rtc_gpio_pullup_en(gpio_num_t pin)
{
    assert(pin == BOARD_PIN_SETUP_BUTTON);
    return ESP_OK;
}
esp_err_t rtc_gpio_pulldown_dis(gpio_num_t pin)
{
    assert(pin == BOARD_PIN_SETUP_BUTTON);
    return ESP_OK;
}
esp_err_t gpio_intr_disable(gpio_num_t pin)
{
    (void)pin;
    return ESP_OK;
}
esp_err_t gpio_intr_enable(gpio_num_t pin)
{
    (void)pin;
    return ESP_OK;
}
esp_err_t gpio_set_intr_type(gpio_num_t pin, int mode)
{
    (void)pin;
    (void)mode;
    return ESP_OK;
}
esp_err_t gpio_wakeup_enable(gpio_num_t pin, int mode)
{
    (void)pin;
    (void)mode;
    return ESP_OK;
}
esp_err_t gpio_wakeup_disable(gpio_num_t pin)
{
    (void)pin;
    return ESP_OK;
}
bool esp_sleep_is_valid_wakeup_gpio(gpio_num_t pin) { return pin == BOARD_PIN_SETUP_BUTTON; }
esp_err_t esp_sleep_enable_gpio_wakeup(void) { return ESP_OK; }
esp_err_t esp_sleep_enable_ext1_wakeup_io(uint64_t pins, int mode)
{
    (void)pins;
    (void)mode;
    return ESP_OK;
}
uint32_t esp_sleep_get_wakeup_causes(void) { return s_causes; }
esp_err_t esp_sleep_disable_wakeup_source(int source)
{
    assert(source == ESP_SLEEP_WAKEUP_ALL || source == ESP_SLEEP_WAKEUP_EXT0);
    if (source == ESP_SLEEP_WAKEUP_EXT0)
    {
        s_restores++;
    }
    return ESP_OK;
}
esp_err_t esp_sleep_enable_timer_wakeup(uint64_t duration_us)
{
    assert(duration_us == 60000000u);
    return ESP_OK;
}
esp_err_t esp_sleep_enable_ext0_wakeup(gpio_num_t pin, int level)
{
    assert(pin == BOARD_PIN_SETUP_BUTTON && level == 0);
    s_arms++;
    if (s_press_at_arm)
    {
        s_level = 0;
    }
    return s_fail_arm ? ESP_FAIL : ESP_OK;
}
esp_err_t esp_light_sleep_start(void)
{
    assert(s_arms == 1u);
    s_light_entries++;
    s_level = s_hold_on_wake ? 0 : 1;
    s_causes = BIT(s_timer_wake ? ESP_SLEEP_WAKEUP_TIMER : ESP_SLEEP_WAKEUP_EXT0);
    return ESP_OK;
}
void esp_deep_sleep_start(void)
{
    assert(s_arms == 1u);
    s_deep_entries++;
}

static void sample(uint64_t now, int level)
{
    s_now = now;
    s_level = level;
    board_setup_button_poll(now);
}

static void debounce(void)
{
    sample(10u, 0);
    sample(20u, 1);
    sample(30u, 0);
    sample(50u, 0);
    assert(!board_setup_button_take_request());
    sample(60u, 0);
    assert(!board_setup_button_take_request());
    sample(3029u, 0);
    assert(!board_setup_button_take_request());
    sample(3030u, 0);
    assert(board_setup_button_take_request());
    sample(10000u, 0);
    assert(!board_setup_button_take_request());
    sample(10010u, 1);
    sample(10030u, 0);
    sample(14000u, 0);
    assert(!board_setup_button_take_request()); /* A bouncing release must not rearm. */
    sample(15000u, 1);
    sample(15030u, 1);
    sample(16000u, 0);
    sample(18999u, 0);
    assert(!board_setup_button_take_request());
    sample(19000u, 0);
    assert(board_setup_button_take_request());
    assert(!board_setup_button_take_request());
}

static void threshold(uint64_t start)
{
    sample(start, 0);
    sample(start + 30u, 0);
    sample(start + 2999u, 0);
    assert(!board_setup_button_take_request());
    sample(start + 3000u, 0);
    assert(board_setup_button_take_request());
    sample(start + 9000u, 0);
    assert(!board_setup_button_take_request());
}

static void interrupted_hold(bool bouncing)
{
    sample(100u, 0);
    sample(130u, 0);
    sample(3098u, 0);
    assert(!board_setup_button_take_request());
    sample(3099u, 1);
    if (bouncing)
    {
        sample(3100u, 0);
        sample(6099u, 0);
        assert(!board_setup_button_take_request());
        sample(6100u, 0);
        assert(board_setup_button_take_request());
    }
    else
    {
        sample(3129u, 1);
        sample(10000u, 1);
        assert(!board_setup_button_take_request());
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *name = argv[1];
    bool enabled = strcmp(name, "disabled") != 0;
    if (strcmp(name, "deep_released") == 0 || strcmp(name, "deep_held") == 0)
    {
        s_causes = BIT(ESP_SLEEP_WAKEUP_EXT0);
        s_level = strcmp(name, "deep_held") == 0 ? 0 : 1;
        s_now = 500u;
    }
    board_power_capture_wake();
    assert(board_setup_button_init(enabled) == ESP_OK);
    if (strcmp(name, "debounce") == 0)
    {
        debounce();
    }
    else if (strcmp(name, "hold_threshold") == 0 || strcmp(name, "hold_uptime64") == 0 ||
             strcmp(name, "hold_zero") == 0)
    {
        threshold(strcmp(name, "hold_uptime64") == 0 ? (UINT64_C(1) << 32u) - 1000u
                  : strcmp(name, "hold_zero") == 0   ? 0u
                                                     : 100u);
    }
    else if (strcmp(name, "qualified_release") == 0)
    {
        sample(100u, 0);
        sample(130u, 0);
        sample(3100u, 0);
        sample(3101u, 1);
        sample(3131u, 1);
        assert(board_setup_button_take_request());
        assert(!board_setup_button_take_request());
    }
    else if (strcmp(name, "short_release") == 0 || strcmp(name, "release_bounce") == 0)
    {
        interrupted_hold(strcmp(name, "release_bounce") == 0);
    }
    else if (strcmp(name, "sleep_preparation") == 0)
    {
        sample(100u, 0);
        sample(130u, 0);
        const board_sleep_req_t request = {.seconds = 60u};
        assert(board_sleep(&request) == BOARD_WAKE_SETUP && s_light_entries == 0u);
        assert(!board_setup_button_take_request());
        sample(3099u, 0);
        assert(!board_setup_button_take_request());
        sample(3100u, 0);
        assert(board_setup_button_take_request());
    }
    else if (!enabled)
    {
        sample(100u, 0);
        sample(1000u, 0);
        assert(board_setup_button_arm_wake() == ESP_OK);
        board_setup_button_restore();
        assert(!board_setup_button_pending() && !board_setup_button_take_request());
        assert(s_input_configs == 0u && s_arms == 0u && s_restores == 0u);
    }
    else if (strcmp(name, "deep_released") == 0 || strcmp(name, "deep_held") == 0)
    {
        assert(board_wake_cause() == BOARD_WAKE_SETUP && !board_setup_button_take_request());
        sample(530u, s_level);
        sample(3499u, s_level);
        assert(!board_setup_button_take_request());
        sample(3500u, s_level);
        assert(board_setup_button_take_request() == (strcmp(name, "deep_held") == 0));
    }
    else if (strcmp(name, "classification") == 0)
    {
        s_causes = BIT(ESP_SLEEP_WAKEUP_EXT0) | BIT(ESP_SLEEP_WAKEUP_TIMER) | BIT(ESP_SLEEP_WAKEUP_EXT1);
        assert(board_power_read_wake_cause() == BOARD_WAKE_SETUP);
        assert(strcmp(board_wake_name(BOARD_WAKE_SETUP), "setup") == 0);
        s_causes = BIT(ESP_SLEEP_WAKEUP_GPIO) | BIT(ESP_SLEEP_WAKEUP_TIMER);
        assert(board_power_read_wake_cause() == BOARD_WAKE_IMU);
    }
    else
    {
        bool deep = strstr(name, "deep") != NULL;
        s_fail_arm = strstr(name, "fail") != NULL;
        s_press_at_arm = strstr(name, "race") != NULL;
        s_timer_wake = strcmp(name, "timer") == 0;
        s_hold_on_wake = strcmp(name, "light_held") == 0;
        const board_sleep_req_t request = {.deep = deep, .seconds = 60u};
        board_wake_t wake = board_sleep(&request);
        assert(s_restores == 1u && s_input_configs == 2u);
        if (s_fail_arm)
        {
            assert(wake == BOARD_WAKE_OTHER && s_light_entries == 0u && s_deep_entries == 0u);
        }
        else if (deep && !s_press_at_arm)
        {
            assert(s_deep_entries == 1u && s_light_entries == 0u);
        }
        else if (s_timer_wake)
        {
            assert(wake == BOARD_WAKE_TIMER && !board_setup_button_take_request());
        }
        else
        {
            assert(wake == BOARD_WAKE_SETUP && !board_setup_button_take_request());
            assert(s_light_entries == (s_press_at_arm ? 0u : 1u));
            assert(s_deep_entries == 0u);
            sample(100u, s_level);
            sample(3099u, s_level);
            assert(!board_setup_button_take_request());
            sample(3100u, s_level);
            assert(board_setup_button_take_request() == (s_level == 0));
        }
    }
    return 0;
}
