#pragma once
static inline int esp_task_wdt_reset(void) { return 0; }
static inline int esp_task_wdt_status(const void *) { return 0; }   // ESP_OK: this task is watched
