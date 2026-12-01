/**
 * @file main.c
 * @brief Start the IVTS application from the ESP-IDF main task.
 *
 * The SDK calls app_main once in task context. It delegates boot composition and worker creation
 * to app_start and owns no persistent state; successful startup returns while the app worker runs.
 */
#include "app/app.h"

/** @brief Compose the firmware and start its app worker from the SDK main task. */
void app_main(void) { app_start(); /* Returns after starting the app task. */ }
