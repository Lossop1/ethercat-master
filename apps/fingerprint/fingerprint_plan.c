#include "fingerprint_plan.h"

#include <stdint.h>

/*
 * 这些对象是 CiA 402/CoE 通用诊断事实，与具体 PDO 索引无关。
 *
 * 本表混了两类对象：通用（1000h/1018h/1C32h/1C33h/603Fh/6060h/6075h/6076h/608Fh/
 * 6091h/60C2h/6502h）与**本厂商扩展**（2002h 输入模式、2008h 环路增益、2013h MIT
 * 增益）。后者不属于 CiA 402，换一个厂商就没有；本工具对它们只读、且允许失败：
 * 读不到时该项标记为失败，不影响其余事实。把这条写在这里，是因为工具本身叫
 * "指纹"，输出里看不出哪些是标准、哪些是某一家自己的。
 */
static const emaster_sdo_request_t common_requests[] = {
    {UINT16_C(0x1008), UINT8_C(0x00), "device_name", EMASTER_SDO_STRING},
    {UINT16_C(0x1009), UINT8_C(0x00), "hardware_version", EMASTER_SDO_STRING},
    {UINT16_C(0x100A), UINT8_C(0x00), "software_version", EMASTER_SDO_STRING},
    {UINT16_C(0x1018), UINT8_C(0x01), "identity_vendor_id", EMASTER_SDO_U32},
    {UINT16_C(0x1018), UINT8_C(0x02), "identity_product_code", EMASTER_SDO_U32},
    {UINT16_C(0x1018), UINT8_C(0x03), "identity_revision", EMASTER_SDO_U32},
    {UINT16_C(0x1018), UINT8_C(0x04), "identity_serial_number", EMASTER_SDO_U32},
    {UINT16_C(0x10F1), UINT8_C(0x02), "sync_error_counter_limit", EMASTER_SDO_U16},
    {UINT16_C(0x1C32), UINT8_C(0x01), "sm2_sync_type", EMASTER_SDO_U16},
    {UINT16_C(0x1C32), UINT8_C(0x02), "sm2_cycle_time_ns", EMASTER_SDO_U32},
    {UINT16_C(0x1C32), UINT8_C(0x04), "sm2_supported_sync_types", EMASTER_SDO_U16},
    {UINT16_C(0x1C32), UINT8_C(0x05), "sm2_minimum_cycle_time_ns", EMASTER_SDO_U32},
    {UINT16_C(0x1C32), UINT8_C(0x0A), "sm2_sync0_cycle_time_ns", EMASTER_SDO_U32},
    {UINT16_C(0x1C32), UINT8_C(0x0B), "sm2_event_missed_count", EMASTER_SDO_U16},
    {UINT16_C(0x1C32), UINT8_C(0x0C), "sm2_cycle_too_small_count", EMASTER_SDO_U16},
    {UINT16_C(0x1C32), UINT8_C(0x0D), "sm2_shift_too_short_count", EMASTER_SDO_U16},
    {UINT16_C(0x1C32), UINT8_C(0x20), "sm2_sync_error", EMASTER_SDO_U8},
    {UINT16_C(0x1C33), UINT8_C(0x01), "sm3_sync_type", EMASTER_SDO_U16},
    {UINT16_C(0x1C33), UINT8_C(0x02), "sm3_cycle_time_ns", EMASTER_SDO_U32},
    {UINT16_C(0x1C33), UINT8_C(0x04), "sm3_supported_sync_types", EMASTER_SDO_U16},
    {UINT16_C(0x1C33), UINT8_C(0x05), "sm3_minimum_cycle_time_ns", EMASTER_SDO_U32},
    {UINT16_C(0x1C33), UINT8_C(0x0A), "sm3_sync0_cycle_time_ns", EMASTER_SDO_U32},
    {UINT16_C(0x1C33), UINT8_C(0x0B), "sm3_event_missed_count", EMASTER_SDO_U16},
    {UINT16_C(0x1C33), UINT8_C(0x0C), "sm3_cycle_too_small_count", EMASTER_SDO_U16},
    {UINT16_C(0x1C33), UINT8_C(0x0D), "sm3_shift_too_short_count", EMASTER_SDO_U16},
    {UINT16_C(0x1C33), UINT8_C(0x20), "sm3_sync_error", EMASTER_SDO_U8},
    {UINT16_C(0x2002), UINT8_C(0x01), "input_mode", EMASTER_SDO_U16},
    {UINT16_C(0x603F), UINT8_C(0x00), "error_code", EMASTER_SDO_U16},
    {UINT16_C(0x6060), UINT8_C(0x00), "mode_of_operation", EMASTER_SDO_I8},
    {UINT16_C(0x6075), UINT8_C(0x00), "motor_rated_current", EMASTER_SDO_U32},
    {UINT16_C(0x6076), UINT8_C(0x00), "motor_rated_torque", EMASTER_SDO_U32},
    {UINT16_C(0x608F), UINT8_C(0x01), "encoder_increments", EMASTER_SDO_U32},
    {UINT16_C(0x608F), UINT8_C(0x02), "encoder_motor_revolutions", EMASTER_SDO_U32},
    {UINT16_C(0x6091), UINT8_C(0x01), "gear_motor_revolutions", EMASTER_SDO_U32},
    {UINT16_C(0x6091), UINT8_C(0x02), "gear_shaft_revolutions", EMASTER_SDO_U32},
    {UINT16_C(0x60C2), UINT8_C(0x01), "interpolation_time_period", EMASTER_SDO_U8},
    {UINT16_C(0x60C2), UINT8_C(0x02), "interpolation_time_index", EMASTER_SDO_I8},
    {UINT16_C(0x6502), UINT8_C(0x00), "supported_drive_modes", EMASTER_SDO_U32},
    /* 控制环增益参数 (2008h) */
    {UINT16_C(0x2008), UINT8_C(0x01), "velocity_loop_kp", EMASTER_SDO_U16},
    {UINT16_C(0x2008), UINT8_C(0x02), "velocity_loop_ki", EMASTER_SDO_U16},
    {UINT16_C(0x2008), UINT8_C(0x03), "velocity_loop_kd", EMASTER_SDO_U16},
    {UINT16_C(0x2008), UINT8_C(0x04), "position_loop_kp", EMASTER_SDO_U16},
    {UINT16_C(0x2008), UINT8_C(0x05), "position_loop_ki", EMASTER_SDO_U16},
    {UINT16_C(0x2008), UINT8_C(0x06), "position_loop_kd", EMASTER_SDO_U16},
    {UINT16_C(0x2008), UINT8_C(0x07), "current_loop_kp", EMASTER_SDO_U16},
    {UINT16_C(0x2008), UINT8_C(0x08), "current_loop_ki", EMASTER_SDO_U16},
    {UINT16_C(0x2008), UINT8_C(0x09), "current_loop_kd", EMASTER_SDO_U16},
    /*
     * MIT 复合控制律的两个增益（0x2013「Mit Parameters」）。它们和 2008h 那组一样
     * 不属于 CiA 402，是这台家族的厂商对象；本工具在 PRE-OP 只读，读过之后驱动器
     * 里还是原值。类型按 ESI 记的 DINT —— 2008h 那组是 Uint16，显示成无符号没有
     * 损失，这两个是有符号的，读成 u32 会把负值印成一个巨大的正数。
     */
    {UINT16_C(0x2013), UINT8_C(0x01), "mit_kp", EMASTER_SDO_I32},
    {UINT16_C(0x2013), UINT8_C(0x02), "mit_kd", EMASTER_SDO_I32},
    /*
     * HI15（EtherCAT IMU/VRU）的测量对象：0x6000 子项 1..12 是它的全部输出。
     * 类型按 ESI：前 11 项是 REAL32（按有符号整数读，再按 float 解释），
     * 0x0C 是 UINT32 毫秒计数。这些对象在 PRE-OP 就能读（它们是 PDO 源，
     * 不依赖过程数据交换），所以只接传感器也能验它是否有真实数值。
     */
    {UINT16_C(0x6000), UINT8_C(0x01), "imu_acc_x", EMASTER_SDO_I32},
    {UINT16_C(0x6000), UINT8_C(0x02), "imu_acc_y", EMASTER_SDO_I32},
    {UINT16_C(0x6000), UINT8_C(0x03), "imu_acc_z", EMASTER_SDO_I32},
    {UINT16_C(0x6000), UINT8_C(0x04), "imu_gyr_x", EMASTER_SDO_I32},
    {UINT16_C(0x6000), UINT8_C(0x05), "imu_gyr_y", EMASTER_SDO_I32},
    {UINT16_C(0x6000), UINT8_C(0x06), "imu_gyr_z", EMASTER_SDO_I32},
    {UINT16_C(0x6000), UINT8_C(0x07), "imu_qw", EMASTER_SDO_I32},
    {UINT16_C(0x6000), UINT8_C(0x08), "imu_qx", EMASTER_SDO_I32},
    {UINT16_C(0x6000), UINT8_C(0x09), "imu_qy", EMASTER_SDO_I32},
    {UINT16_C(0x6000), UINT8_C(0x0A), "imu_qz", EMASTER_SDO_I32},
    {UINT16_C(0x6000), UINT8_C(0x0B), "imu_temperature", EMASTER_SDO_I32},
    {UINT16_C(0x6000), UINT8_C(0x0C), "imu_system_time", EMASTER_SDO_U32},
};

static bool append_request(emaster_sdo_request_t *requests, size_t capacity, size_t *count,
                           emaster_sdo_request_t request)
{
    size_t index;

    for (index = 0U; index < *count; ++index)
    {
        if (requests[index].index == request.index &&
            requests[index].subindex == request.subindex)
        {
            return true;
        }
    }
    if (*count >= capacity)
    {
        return false;
    }
    requests[*count] = request;
    ++*count;
    return true;
}

bool emaster_fingerprint_sdo_plan(emaster_sdo_request_t *requests, size_t capacity,
                                  size_t *request_count)
{
    size_t count = 0U;
    size_t request_index;

    if (requests == NULL || request_count == NULL || capacity == 0U)
    {
        return false;
    }
    for (request_index = 0U;
         request_index < sizeof(common_requests) / sizeof(common_requests[0]); ++request_index)
    {
        if (!append_request(requests, capacity, &count, common_requests[request_index]))
        {
            return false;
        }
    }
    *request_count = count;
    return true;
}
