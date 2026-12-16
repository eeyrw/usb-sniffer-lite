// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2021, Alex Taradov <alex@taradov.com>. All rights reserved.

#ifndef _HAL_GPIO_H_
#define _HAL_GPIO_H_

/*- Includes ----------------------------------------------------------------*/
#include "hardware/gpio.h"

/*- Definitions -------------------------------------------------------------*/
#define HAL_GPIO_PIN(name, port, pin, func)					\
  static inline void HAL_GPIO_##name##_set(void)				\
  {										\
    sio_hw->gpio_set = (1u << (pin));						\
    (void)HAL_GPIO_##name##_set;						\
  }										\
										\
  static inline void HAL_GPIO_##name##_clr(void)				\
  {										\
    sio_hw->gpio_clr = (1u << (pin));						\
    (void)HAL_GPIO_##name##_clr;						\
  }										\
										\
  static inline void HAL_GPIO_##name##_toggle(void)				\
  {										\
    sio_hw->gpio_togl = (1u << (pin));						\
    (void)HAL_GPIO_##name##_toggle;						\
  }										\
										\
  static inline void HAL_GPIO_##name##_write(int value)				\
  {										\
    if (value)									\
      sio_hw->gpio_set = (1u << (pin));						\
    else									\
      sio_hw->gpio_clr = (1u << (pin));						\
    (void)HAL_GPIO_##name##_write;						\
  }										\
										\
  static inline void HAL_GPIO_##name##_in(void)					\
  {										\
    gpio_set_function(pin, GPIO_FUNC_SIO);					\
    gpio_set_dir(pin, GPIO_IN);							\
    gpio_disable_pulls(pin);							\
    gpio_set_input_enabled(pin, true);						\
    (void)HAL_GPIO_##name##_in;							\
  }										\
										\
  static inline void HAL_GPIO_##name##_out(void)				\
  {										\
    gpio_set_function(pin, GPIO_FUNC_SIO);					\
    gpio_set_dir(pin, GPIO_OUT);						\
    (void)HAL_GPIO_##name##_out;						\
  }										\
										\
  static inline void HAL_GPIO_##name##_init(void)				\
  {										\
    gpio_set_function(pin, (func));						\
    (void)HAL_GPIO_##name##_init;						\
  }										\
										\
  static inline void HAL_GPIO_##name##_pullup(void)				\
  {										\
    gpio_pull_up(pin);								\
    (void)HAL_GPIO_##name##_pullup;						\
  }										\
										\
  static inline void HAL_GPIO_##name##_pulldown(void)				\
  {										\
    gpio_pull_down(pin);							\
    (void)HAL_GPIO_##name##_pulldown;						\
  }										\
										\
  static inline int HAL_GPIO_##name##_read(void)				\
  {										\
    return (sio_hw->gpio_in & (1u << (pin))) != 0;				\
    (void)HAL_GPIO_##name##_read;						\
  }										\
										\
  static inline void HAL_GPIO_##name##_funcsel(int fn)				\
  {										\
    gpio_set_function(pin, (gpio_function_t)(fn));				\
    (void)HAL_GPIO_##name##_funcsel;						\
  }

#endif // _HAL_GPIO_H_
