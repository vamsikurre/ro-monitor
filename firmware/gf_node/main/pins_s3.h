/*
 * pins_s3.h - utility node 0x06 on the ESP32-S3 DevKitC-1 N16R8.
 * Pin plan: docs/superpowers/specs/2026-11-10-s3-utility-node-hardware-design.md §3.
 * Kept out of gf.h so docs/check_pinmap.py keeps checking the ESP32 map it knows.
 */
#pragma once

/* CT bias board S1-S6 -> GPIO 1 2 4 5 6 7 (ADC1 CH0 1 3 4 5 6), mapped in sensors_util.c */
#define GPIO_PUMP_ON        21      /* opto ch 2, low = Astero PUMP ON closed */
#define GPIO_SUMP_FLOAT     18      /* opto ch 1, low = float loop closed */
#define GPIO_RLY_BORE_START 15      /* HW-316 low-trigger, 10 k pull-up to 3V3; 1 s pulse */
#define GPIO_RLY_BORE_STOP  16
#define GPIO_RLY_SUMP_STOP  17
#define GPIO_I2C_SDA        40      /* SHT40 */
#define GPIO_I2C_SCL        41
#define RLY_ON              0       /* active low */
#define GF_SHT40            1
