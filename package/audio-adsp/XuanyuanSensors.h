// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct XuanyuanSensorSnapshot {
    uint32_t glink_ipcrtr_up, glink_frpc_up;
    uint32_t frpc_smmu_ok, frpc_listener_ok;
    int32_t frpc_init2_rc, frpc_reg_rc;
    uint32_t frpc_rev_calls;
    uint32_t qrtr_sns_found, qrtr_sns_node, qrtr_sns_port;
    uint32_t suid_mask;
    uint32_t accel_samples, gyro_samples, als_samples, prox_samples, mag_samples;
    uint32_t orient; // 1 portrait, 2 upside down, 3 landscape left, 4 landscape right
    int32_t accel_mg[3], gyro_mrads[3], als_mlux;
    uint32_t prox_valid, prox_near, err;
    uint32_t pressure_samples;
    int32_t mag_mut[3], pressure_mhpa;
} XuanyuanSensorSnapshot;

// Shared with arm64e userland. Keep the sample ABI at 64 bytes.
typedef struct XuanyuanSensorSample {
    uint32_t version;
    uint32_t seq;
    uint64_t timestamp_abs;
    int32_t accel_mg[3];
    int32_t gyro_mrads[3];
    uint32_t als_mlux;
    uint32_t accel_samples;
    uint32_t gyro_samples;
    uint32_t als_samples;
    uint32_t prox_samples;
    uint8_t suid_mask;       // SUID bits 0..7.
    uint8_t prox_valid : 1;
    uint8_t prox_near : 1;
    uint8_t reserved : 6;
    uint8_t orient;          // UIDeviceOrientation 1..6.
    uint8_t override_mask;   // bit0=orientation, bit1=ALS, bit2=proximity.
} XuanyuanSensorSample;

typedef struct XuanyuanSensorSampleV2 {
    XuanyuanSensorSample base;
    int32_t mag_mut[3];
    uint32_t mag_samples;
    int32_t pressure_mhpa;
    uint32_t pressure_samples;
    uint32_t reserved_v2[2];
} XuanyuanSensorSampleV2;

#ifdef __cplusplus
static_assert(sizeof(XuanyuanSensorSampleV2) == 96, "Xuanyuan sensor sample V2 ABI");
static_assert(sizeof(XuanyuanSensorSample) == 64 && offsetof(XuanyuanSensorSample, suid_mask) == 60 &&
              offsetof(XuanyuanSensorSample, orient) == 62, "Xuanyuan sensor sample ABI");
#else
_Static_assert(sizeof(XuanyuanSensorSampleV2) == 96, "Xuanyuan sensor sample V2 ABI");
_Static_assert(sizeof(XuanyuanSensorSample) == 64 && offsetof(XuanyuanSensorSample, suid_mask) == 60 &&
               offsetof(XuanyuanSensorSample, orient) == 62, "Xuanyuan sensor sample ABI");
#endif

enum XuanyuanSensorsMethod {
    XuanyuanSensorsMethodGetSample = 0,
    XuanyuanSensorsMethodControl = 1,
    XuanyuanSensorsMethodGetSampleV2 = 2,
};

int xuanyuan_sensors_get_sample(XuanyuanSensorSample *out);
int xuanyuan_sensors_get_sample_v2(XuanyuanSensorSampleV2 *out);
int xuanyuan_sensors_control(const char *command);
void xuanyuan_sensors_get_snapshot(XuanyuanSensorSnapshot *out);
void xuanyuan_sensors_set_gyro_enabled(bool enabled);
void xuanyuan_sensors_set_mag_enabled(bool enabled);
void xuanyuan_sensors_set_pressure_enabled(bool enabled);
// wake_dark allows the DSP to wake the application processor for proximity.
void xuanyuan_sensors_set_prox_enabled(bool enabled, bool wake_dark);

#ifdef __cplusplus
}

// The ADSP thread owns both GLINK channels. Receive callbacks only enqueue
// data, and a TX packet remains queued until the ADSP thread acknowledges it.
enum class XuanyuanSensorLink { Ipcrtr, FastRpc };
constexpr uint32_t XuanyuanSensorTxBytes = 352;
struct XuanyuanSensorTx {
    uint32_t bytes;
    uint8_t data[XuanyuanSensorTxBytes];
};

bool xuanyuan_sensors_start();
void xuanyuan_sensors_link(XuanyuanSensorLink link, bool up);
void xuanyuan_sensors_receive(XuanyuanSensorLink link, const uint8_t *data, uint32_t bytes);
bool xuanyuan_sensors_take_ipcrtr_tx(XuanyuanSensorTx &out);
bool xuanyuan_sensors_take_fastrpc_tx(XuanyuanSensorTx &out);
void xuanyuan_sensors_finish_tx(XuanyuanSensorLink link, bool sent, bool retry);
void xuanyuan_sensors_dsp_stopped();
#endif
