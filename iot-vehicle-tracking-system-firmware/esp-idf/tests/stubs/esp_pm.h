/**
 * @file stubs/esp_pm.h
 * @brief Satisfy the board power-management include when host PM support is disabled.
 *
 * Host configuration excludes the SDK power-management branch, so no PM types or functions are
 * needed here. This header owns no state and must remain usable without target dependencies.
 */
#pragma once
/* Automatic light sleep is disabled in the host sdkconfig stub. */
