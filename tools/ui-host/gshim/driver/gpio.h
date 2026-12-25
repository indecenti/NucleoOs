// ui-host shim: the GPIO calls nucleo_ui.cpp's board check makes (no pins on the PC).
#pragma once
typedef int gpio_num_t;
enum { GPIO_NUM_8 = 8, GPIO_NUM_9 = 9, GPIO_MODE_INPUT = 1, GPIO_PULLDOWN_ONLY = 1 };
static inline int gpio_reset_pin(gpio_num_t) { return 0; }
static inline int gpio_set_direction(gpio_num_t, int) { return 0; }
static inline int gpio_set_pull_mode(gpio_num_t, int) { return 0; }
static inline int gpio_get_level(gpio_num_t) { return 0; }
