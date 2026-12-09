#ifndef EMASTER_BUS_CONTROL_SESSION_H
#define EMASTER_BUS_CONTROL_SESSION_H

#include "emaster/audit/run_audit.h"
#include "emaster/cia402/controller.h"
#include "emaster/cyclic/timing.h"
#include "emaster/diagnostics/error_class.h"
#include "emaster/motion/external_target_buffer.h"
#include "emaster/motion/relative_position.h"
#include "emaster/motion/position_target.h"
/* 设点通道的拒收原因枚举。报告里存的是它的取值，类型摆在这里避免两处各抄一份。 */
#include "emaster/setpoint/server.h"
#include "emaster/session/session_plan.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* CiA 402 控制会话的建立、周期运行和清理结果。 */
typedef enum
{
    EMASTER_CONTROL_SESSION_OK = 0,
    EMASTER_CONTROL_SESSION_INVALID_ARGUMENT,
    EMASTER_CONTROL_SESSION_INTERFACE_OPEN_FAILED,
    EMASTER_CONTROL_SESSION_INTERFACE_NOT_READY,
    EMASTER_CONTROL_SESSION_NO_SLAVES,
    EMASTER_CONTROL_SESSION_TOPOLOGY_MISMATCH,
    EMASTER_CONTROL_SESSION_PREOP_NOT_REACHED,
    EMASTER_CONTROL_SESSION_IDENTITY_MISMATCH,
    EMASTER_CONTROL_SESSION_PDO_MISMATCH,
    EMASTER_CONTROL_SESSION_SDO_WRITE_FAILED,
    EMASTER_CONTROL_SESSION_SDO_READBACK_FAILED,
    EMASTER_CONTROL_SESSION_PROCESS_MAP_FAILED,
    EMASTER_CONTROL_SESSION_SAFE_OP_NOT_REACHED,
    EMASTER_CONTROL_SESSION_OUT_OF_MEMORY,
    EMASTER_CONTROL_SESSION_DC_CONFIG_FAILED,
    EMASTER_CONTROL_SESSION_SYNC0_CONFIG_FAILED,
    EMASTER_CONTROL_SESSION_WKC_MISMATCH,
    EMASTER_CONTROL_SESSION_OP_NOT_REACHED,
    EMASTER_CONTROL_SESSION_FEEDBACK_INVALID,
    EMASTER_CONTROL_SESSION_CONTROLLER_FAILED,
    EMASTER_CONTROL_SESSION_DRIVE_FAULT,
    EMASTER_CONTROL_SESSION_INTERNAL_LIMIT_ACTIVE,
    EMASTER_CONTROL_SESSION_MOTION_INVALID,
    EMASTER_CONTROL_SESSION_FOLLOWING_ERROR,
    EMASTER_CONTROL_SESSION_CYCLE_WAIT_FAILED,
    EMASTER_CONTROL_SESSION_DC_SYNC_FAILED,
    EMASTER_CONTROL_SESSION_SAFE_STOP_FAILED,
    EMASTER_CONTROL_SESSION_RESTORE_INIT_FAILED,
    EMASTER_CONTROL_SESSION_AUDIT_FAILED,
    EMASTER_CONTROL_SESSION_CYCLE_DEADLINE_MISSED,
    EMASTER_CONTROL_SESSION_ALL_AXES_FAULTED,
    /*
     * 停机循环跑满仍不满足判据，但末拍每轴都解得出状态、都不是 Operation enabled
     * ——轴确实已经离开了运行使能，只是没碰到判据。与 SAFE_STOP_FAILED 分开，
     * 是因为两者的处置相反：这一档要查的是判据（掩码没填），那一档要查的是总线或
     * 驱动器不配合。合成一个词会让客户对惯常出现的红失去反应。
     */
    EMASTER_CONTROL_SESSION_STOP_UNCONFIRMED,
    /*
     * 外部目标被合理性判据拒收。**不中止会话**：只表示这一条目标没有被采纳，
     * 上一目标继续保持，其余轴照常跑。它与上面每一个值不同——那些都是"会话到此
     * 为止"，这一条是"这一条命令没进门"。
     *
     * 为什么必须单独成值而不是并进 MOTION_INVALID：MOTION_INVALID 的处置是中止
     * 全会话、全轴失能。一条符号写反的目标会让整台机器人瘫掉，而那恰恰是最需要
     * "其余部分继续"的时候。
     */
    EMASTER_CONTROL_SESSION_TARGET_REJECTED,
    /*
     * 回零失败：驱动器置了状态字 bit13（homing error）。参考点没找到，或者找到的
     * 不是这一套参数要的那一个。会话按故障停机，报告里逐轴记 bit12/bit13 的首次时刻。
     */
    EMASTER_CONTROL_SESSION_HOMING_FAILED,
    /*
     * 回零超时：到 completion_timeout_ms 仍没有全部轴报 bit12。与 HOMING_FAILED
     * 分开，是因为处置不同——这一档先查时限够不够、轴是不是卡在硬限位上，而不是
     * 查回零方法号或开关接线。
     */
    EMASTER_CONTROL_SESSION_HOMING_TIMEOUT
} emaster_control_session_status_t;

/*
 * P9.3: 停机时"发出停用帧"这一步失败在哪。
 *
 * 此前出口只有 safe_state_reached 一个 bool，两种完全不同的失败混在一起：
 * 「交换失败」（帧发出去没回来，或压根没发出去）与「驱动器始终没到安全停止态」
 * （帧都正常，驱动器不配合）——前者要继续修通信，后者要查驱动器，处置相反。
 * safe_output_sent 的口径修复（2026-09-15）已经分出"发了但未确认"与"根本没发"，
 * 这里补的是另一个维度。
 */
typedef enum
{
    EMASTER_SHUTDOWN_STOP_FAULT_NONE = 0,
    /* 进入停机循环前，控制器本地拒绝把目标切成 SAFE_STOP。 */
    EMASTER_SHUTDOWN_STOP_FAULT_CONTROLLER_SETUP_FAILED,
    /* 交换前就中止：控制器步进或过程映像更新失败，这一拍连帧都没发。 */
    EMASTER_SHUTDOWN_STOP_FAULT_ABORTED_BEFORE_EXCHANGE,
    /* 交换返回非 OK：帧的去向看 safe_output_sent，逐拍现场看 shutdown_cycles。 */
    EMASTER_SHUTDOWN_STOP_FAULT_EXCHANGE_FAILED,
    /* 循环跑满 EC_TIMEOUTSTATE 仍不见全部轴安全停止：通信本身没报错。 */
    EMASTER_SHUTDOWN_STOP_FAULT_TIMEOUT_NO_SAFE_STATE
} emaster_shutdown_stop_fault_t;

/*
 * 停机循环按哪条判据判定"全部轴都已安全停止"。
 *
 * 两条判据：设备档给的掩码（safe_stop_status_mask / _value），或标准 CiA 402 的两个
 * 状态（Switch-on-disabled / Not-ready-to-switch-on）。**只要有轴没填掩码，这一轮就
 * 只能走标准判据**——那种轴在任何一拍上都可能只满足标准判据，而掩码为 0 时标准判据
 * 是唯一出口。
 *
 * 单独立这一列，是因为"判据不合适"和"驱动器不配合"在报告里长得一样：掩码没填时
 * 循环必然白等满超时，两种情形都是同一个超时值、同一组计数。
 */
typedef enum
{
    EMASTER_SHUTDOWN_CRITERION_NONE = 0,        /* 停机循环没跑到判据 */
    EMASTER_SHUTDOWN_CRITERION_DEVICE_MASK,     /* 每轴都有掩码 */
    EMASTER_SHUTDOWN_CRITERION_STANDARD_CIA402  /* 有轴没掩码，退到标准状态 */
} emaster_shutdown_stop_criterion_t;

/* 对外暴露稳定的产品生命周期，不要求调用者解析 SOEM 或 CiA 402 内部状态 */
typedef enum
{
    EMASTER_CONTROL_STATE_INITIALIZING = 0,
    EMASTER_CONTROL_STATE_SAFE_OP,
    EMASTER_CONTROL_STATE_OPERATIONAL,
    EMASTER_CONTROL_STATE_ENABLING,
    EMASTER_CONTROL_STATE_RUNNING,
    EMASTER_CONTROL_STATE_STOPPING,
    EMASTER_CONTROL_STATE_STOPPED,
    EMASTER_CONTROL_STATE_FAULTED
} emaster_control_state_t;

/*
 * P12.1: 停机请求的来源。写进报告，好让"这一轮是谁让它停的"成为报告自己能回答的
 * 问题——套接字 stop/shutdown 与 SIGINT 走同一条安全链路，差别只有这一个字段。
 *
 * 叫 APPLICATION 而不是 SIGNAL：主站之外的那条回调也可能因为"保持阶段跑完了"
 * 这类非信号理由返回真，把它一律读成信号会得出错误结论。
 */
typedef enum
{
    EMASTER_STOP_SOURCE_NONE = 0,
    EMASTER_STOP_SOURCE_APPLICATION,
    EMASTER_STOP_SOURCE_COMMAND
} emaster_stop_source_t;

/* P2.5: 单轴状态，用于故障隔离和恢复 */
typedef enum
{
    EMASTER_AXIS_STATUS_NORMAL = 0,     /* 正常运行 */
    EMASTER_AXIS_STATUS_FAULTED,        /* 故障，已隔离 */
    EMASTER_AXIS_STATUS_RECOVERING,     /* 恢复中 */
    EMASTER_AXIS_STATUS_ISOLATED        /* 手动隔离（预留） */
} emaster_axis_status_t;

/* 每轴 DC 结果同时保存方案请求值、SOEM 生效状态和 ESC 寄存器读回值。 */
typedef struct
{
    bool requested;
    bool slave_capable;
    bool sync0_requested;
    bool sync0_active;
    bool register_read_succeeded;
    uint32_t requested_cycle_ns;
    uint32_t observed_cycle_ns;
    int32_t requested_shift_ns;
    int32_t soem_shift_ns;
    uint16_t requested_assign_activate;
    uint16_t observed_assign_activate;
} emaster_dc_axis_result_t;

/*
 * 逐轴 al_status_code_decoded 是从哪一个坐标选出来的（见该字段处的说明）。
 * "无" 表示四个坐标都没有可信读数——不是"轴没问题"。
 */
typedef enum
{
    EMASTER_AL_ORIGIN_NONE = 0,
    EMASTER_AL_ORIGIN_FIRST_MISMATCH,      /* 首次计数不符时那次广播读 */
    EMASTER_AL_ORIGIN_SHUTDOWN_ENTRY,      /* 刚进入停机 */
    EMASTER_AL_ORIGIN_SHUTDOWN_PRE_STOP,   /* 发出第一个安全停机帧之前 */
    EMASTER_AL_ORIGIN_SHUTDOWN,            /* 退出周期后、切诊断状态前 */
    EMASTER_AL_ORIGIN_SHUTDOWN_EXIT        /* 已广播全体回 INIT 之后 */
} emaster_al_origin_t;

/* 逐轴 drive_error_code_decoded 的来源。 */
typedef enum
{
    EMASTER_DRIVE_ORIGIN_NONE = 0,
    EMASTER_DRIVE_ORIGIN_RUNTIME,   /* 运行期观测线程的慢速轮询 */
    EMASTER_DRIVE_ORIGIN_SHUTDOWN,  /* 停机终态诊断 */
    EMASTER_DRIVE_ORIGIN_SAFEOP     /* SAFE-OP 模式读回时的诊断 */
} emaster_drive_error_origin_t;

/*
 * 驱动故障对象来自供应商对象字典。read_succeeded 为 false 时，其余数值不得用于
 * 判断驱动状态；保留读取结果而不在总线层解释厂商故障码，避免协议执行与设备语义耦合。
 */
typedef struct
{
    bool read_succeeded;
    uint16_t cia402_error_code;
    uint8_t error_register;
    uint32_t extended_servo_error_code;
    uint32_t servo_error_code;
} emaster_drive_diagnostic_t;

/*
 * 对应 EtherCAT 同步管理器参数对象 1C32/1C33。计数器在周期退出后读取，可能包含
 * 退出期间的事件，不能单独据此推断首次故障原因。
 */
typedef struct
{
    bool read_succeeded;
    uint16_t sm_event_missed;
    uint16_t cycle_time_too_small;
    uint16_t shift_time_too_short;
    bool sync_error;
} emaster_sync_diagnostic_t;

/* 报告里逐条写出的"设备实际与声明不同"的条目上限；超出部分只计数。 */
enum { EMASTER_CONTROL_SESSION_PDO_DIFFERENCE_SLOTS = 4 };

typedef struct
{
    uint16_t position;
    uint32_t actual_vendor_id;
    uint32_t actual_product_code;
    uint32_t actual_revision;
    bool identity_match;
    /*
     * 序列号核对。checked 只有在拓扑登记了序列号时才为真；read 说邮箱到底读没
     * 读到；match 是"读到且等于登记值"。三者分开，报告才能区分"没登记"、
     * "登记了但读不到"和"读到了但不是这台"。
     */
    bool serial_number_checked;
    bool serial_number_read;
    uint32_t actual_serial_number;
    bool serial_number_match;
    bool pdo_match;
    bool process_map_match;
    /*
     * 设备实际映射与设备档声明不同、但主站按设备实际建了映像时为真。差异逐条记在下面
     * （最多这么多条），报告里要写清主站到底采用了什么 —— 采用本身不拦会话，但不写出来
     * 就等于没人知道映像的字节是从哪张表来的。
     */
    bool pdo_device_mapping_adopted;
    uint32_t pdo_device_mapping_difference_count;
    emaster_pdo_layout_difference_t pdo_device_mapping_differences[
        EMASTER_CONTROL_SESSION_PDO_DIFFERENCE_SLOTS];
    uint16_t pdo_assignment_failed_index;
    uint8_t pdo_assignment_failed_subindex;
    bool pdo_assignment_abort_code_available;
    uint32_t pdo_assignment_abort_code;
    /*
     * 同步管理（1C32/1C33）的同步类型：设备声明支持哪几档，主站最终用的就是哪一档。
     * 方案里那个值是台架实测的，收不收由设备决定（MT 台架实测：方案值 0x0022 被回
     * 0x06090030「值超出范围」，它的 1C33:03 只声明到 DC SYNC0）。被顶替时为真，
     * 实际用的值记在下面 —— 报告里印方案值而设备停在另一档，就是一处安静的谎。
     */
    bool sm_sync_type_substituted;
    uint16_t sm2_sync_type_used;
    uint16_t sm3_sync_type_used;
    bool output_initialized;
    bool input_decoded;
    bool mode_display_match;
    int8_t requested_mode;
    int8_t mode_display;
    bool mode_command_sdo_read;
    int8_t mode_command_sdo;
    bool mode_display_sdo_read;
    int8_t mode_display_sdo;
    bool software_position_limits_read;
    /*
     * 量程与额定值（6072 最大转矩、6073 最大电流、6075 额定电流、6076 额定转矩）。
     * 只有测量值没有这几个数，报告回答不了"离极限多远"；而且同一批电机可能
     * 被配成不同的限值（台架实测两台就不一致），不记就看不出来。
     */
    bool drive_limits_read;
    uint16_t max_torque_6072;
    uint16_t max_current_6073;
    uint32_t rated_current_6075;
    uint32_t rated_torque_6076;
    int32_t software_position_limit_min;
    int32_t software_position_limit_max;
    bool following_error_read;
    int32_t following_error_actual;
    /*
     * 驱动器自己的跟随误差窗与超时（6065 / 6066），设置期读回。
     *
     * 主站删掉自己那道跟随误差闸以后，"这条保护在不在、值是多少"必须成为出厂可核对的
     * 事实——否则整条链上没人管它。只读不写：窗口是 counts、超时是 ms，都按驱动器口径
     * 原样记。读不回来只记 read=false，不拦会话——它不是主站行使的保护。
     */
    bool following_error_window_read;
    uint32_t following_error_window;
    bool following_error_timeout_read;
    uint16_t following_error_timeout;
    /* 方向（607E）。设备不实现这个对象时用设备档声明的缺省，来源见 polarity_source。 */
    bool polarity_read;
    uint8_t polarity;
    emaster_fact_source_t polarity_source;
    /* 6041 的模式相关反馈位只做统一记录，具体语义由所选模式解释 */
    bool status_warning;
    bool voltage_enabled;
    bool remote;
    bool target_reached;
    bool internal_limit_active;
    uint8_t mode_specific_status;
    uint8_t manufacturer_specific_status;
    /* SAFE-OP 模式初始化后的即时 SDO 读回，用于区分 OP 前后的模式变化。 */
    bool safeop_mode_display_sdo_read;
    int8_t safeop_mode_display_sdo;
    /* SAFE-OP 模式读回同时保留当时的驱动诊断，不与结束时诊断混淆。 */
    emaster_drive_diagnostic_t safeop_drive_diagnostic;
    size_t final_diagnostic_read_count;
    size_t final_diagnostic_success_count;
    uint16_t status_word;
    uint16_t control_word;
    int32_t safeop_actual_position;
    int32_t initial_actual_position;
    int32_t actual_position;
    int32_t target_position;
    int32_t actual_velocity;
    int32_t target_velocity;
    int16_t actual_torque;
    int16_t target_torque;
    /*
     * 本轮是否有客户端送来的力矩（0x6071）。运行时只在两件事同时成立时置真：
     * 该轴的模式把 target_torque 声明进 required_rx_fields，且 PDO 映射里确实
     * 有这一项。两者缺一，力矩就只留在缓冲区里，不写进过程映像——写进去就是
     * "主站替客户端出了一个它没被授权写的量"。
     */
    bool target_torque_valid;
    /* MIT 的两个增益：客户端给了非零值才有效，写进 RxPDO 的 0x2013:1/2。 */
    int32_t target_kp;
    int32_t target_kd;
    bool target_kp_valid;
    bool target_kd_valid;
    /* 速度前馈（0x60FF）。MIT 与 CSP 下都可能有这一格。 */
    bool target_velocity_valid;
    int16_t actual_current;
    uint32_t dc_link_voltage;
    int16_t mosfet_temperature;  /* 0.1°C, from 200Bh:01h */
    int16_t motor_temperature;   /* 0.1°C, from 200Bh:02h */
    /*
     * 上面那一行慢速量（电流/母线电压/两个温度）是不是**真读到的**。
     *
     * 慢速遥测是观测线程 50ms 一轮的 SDO 轮询，报告在停机后才回填，而停机信号会
     * 截断最后一轮——被截断的永远是轴表末尾连续几根。判据用的是"读到过没有"加
     * "多久以前读到的"，所以：
     *   false —— 这一轴整场都没读到过，上面那几个 0 不是读数（渲染时该印「—」）。
     *   true  —— 是真读数；age_ns 是它距报告回填的时长，判断可信度看这一个。
     * 拿 age_ns 当摆设会重新踩回 P11.8：把"没读到"印成 0，与"读到 0"分不开。
     */
    bool slow_telemetry_read;
    uint64_t slow_telemetry_age_ns;
    /*
     * 上面四个值各自的可用性，字段级。
     *
     * slow_telemetry_read 只说明"这一轴至少有一条慢速 SDO 读到过"。设备只声明了其中
     * 一部分对象时（例如 MT 的 ESI 里没有 0x6078 电流），轴级标志为真而电流字段仍是
     * 0——那是"设备不提供"，不是读数。报告把这四列与各自的标志一起写出，渲染端据此
     * 印值或印 na。
     */
    bool actual_current_read;
    bool dc_link_voltage_read;
    bool mosfet_temperature_read;
    bool motor_temperature_read;
    /* 增益参数 (2008h) - 从 SAFE-OP 阶段读取 */
    bool gain_parameters_read;
    uint16_t velocity_loop_kp;   /* 2008h:01h, 0.01 unit */
    uint16_t velocity_loop_ki;   /* 2008h:02h, 0.01 unit */
    uint16_t velocity_loop_kd;   /* 2008h:03h, 0.01 unit */
    uint16_t position_loop_kp;   /* 2008h:04h, 0.01 unit */
    uint16_t position_loop_ki;   /* 2008h:05h, 0.01 unit */
    uint16_t position_loop_kd;   /* 2008h:06h, 0.01 unit */
    uint16_t current_loop_kp;    /* 2008h:07h, 0.01 unit */
    uint16_t current_loop_ki;    /* 2008h:08h, 0.01 unit */
    uint16_t current_loop_kd;    /* 2008h:09h, 0.01 unit */
    int32_t motion_final_position;
    int32_t motion_completion_actual_position;
    int64_t motion_actual_delta_counts;
    uint64_t motion_final_error_counts;
    uint64_t max_following_error_counts;
    uint64_t max_observed_following_error_counts;
    /*
     * 回零（运行方案声明 quantity == none）的进度，逐轴。
     *
     * 回零不是主站规划的轨迹：方法、速度、开关都在驱动器里，主站只置控制字 bit4
     * 启动，然后等状态字 bit12（attained）/ bit13（error）。所以这里记的是**时间
     * 坐标与结果**，不是目标：
     *   configured        本轴的运行模式是回零。
     *   started           主站第一次在 Operation enabled 下发出 bit4 的交换号。
     *   attained          驱动器第一次报 bit12 的交换号；homing_attained 一旦为真
     *                     不再改写，与其它 *_seen 字段同一口径。
     *   error             驱动器报过 bit13（或报完 bit12 之后又置位——按驱动器语义
     *                     那次参考点不可用）。
     *   timeout_ms        本模式配置的完成时限；0 表示运行期没设时限（配置层拒绝
     *                     这种回零方案，但报告要如实写出它看到了什么）。
     */
    bool homing_configured;
    bool homing_started;
    uint64_t homing_start_exchange;
    bool homing_attained;
    uint64_t homing_attained_exchange;
    bool homing_error;
    uint32_t homing_timeout_ms;
    /*
     * 这一轴的外部目标偏移上限（counts），以及它到底有没有被判。
     *
     * 上限由本轴的运行时 position_scale（608F/6091 读回）× 部署给的毫度值折算而来，
     * 所以 25:1 与 28:1 的轴拿到各自的值——这是"逐轴"的全部含义。checked 为假表示
     * 本轴没判：换算用不了（608F/6091 没读回来，或齿轮比为零），此时 limit 为 0，
     * 该轴的目标一律放行。报告里这两项必须一起看：只看 limit=0 会以为"不设防"，
     * 其实可能是"根本没判"。
     */
    uint64_t offset_limit_counts;
    bool offset_limit_checked;
    bool position_scale_match;
    bool motion_direction_match;
    uint32_t output_bytes;
    uint32_t input_bytes;
    uint32_t output_bits;
    uint32_t input_bits;
    size_t output_offset_bytes;
    size_t input_offset_bytes;
    emaster_cia402_state_t cia402_state;
    bool switch_on_disabled_seen;
    bool ready_to_switch_on_seen;
    bool switched_on_seen;
    bool operation_enabled_seen;
    /*
     * 第一次进入 Operation enabled 时读到的 0x6041，原样留作停机判据的推导证据。
     *
     * 为什么要单独存：报告里运行期的 status_word 是最后一拍的，停机之后它已经被
     * 停机循环改写成"停住"的那个值。只有把"使能时长什么样"和"停住时长什么样"放在
     * 一起，人才能算出 safe_stop_status_mask 该填哪一位，而不是靠翻停机循环的采样。
     * 有效性看 operation_enabled_seen：没使能过就没有这个读数。
     */
    uint16_t operation_enabled_status_word;
    emaster_drive_diagnostic_t drive_diagnostic;
    emaster_sync_diagnostic_t sm2_diagnostic;
    emaster_sync_diagnostic_t sm3_diagnostic;
    /*
     * 运行期周期性探测的 1C32/1C33 结果。上面两个 sm2/sm3_diagnostic 只在停机后读一次，
     * 可能包含退出期间的事件，回答不了"驱动器是在运行期就已经带上同步错误，还是丢失只出现在
     * 停机瞬间"。这里记运行期首次读到非零的交换号（0 = 全程未出现）与最后一次读到的值，
     * 用来和 first_cycle_failure 的时间坐标对齐。
     */
    uint64_t sm_sync_probe_count;
    uint64_t sm2_first_error_exchange;
    uint16_t sm2_first_error_missed;
    bool sm2_first_error_sync_error;
    uint16_t sm2_last_missed;
    bool sm2_last_sync_error;
    uint64_t sm3_first_error_exchange;
    uint16_t sm3_first_error_missed;
    bool sm3_first_error_sync_error;
    uint16_t sm3_last_missed;
    bool sm3_last_sync_error;
    /*
     * 第一个 WKC 不符当下的 AL 快照，回答"驱动器此刻还在不在 OP"。更进一步的问法是
     * 驱动器自己的 SM2 事件丢失计数此刻是多少（帧异常在前则接近 0，驱动器监督在前则
     * 已接近阈值）。那个读数走邮箱读 1C32/1C33，而在周期里发邮箱本身就是推出 OP 的
     * 原因之一（见 session_exchange.c 现场函数的说明），所以它和上面的 al_* 同一批、
     * 由观测线程在周期外补读，落在下面两个字段里。
     */
    bool first_mismatch_al_read;
    uint16_t first_mismatch_al_state;
    uint16_t first_mismatch_al_status_code;
    /*
     * 与上面同一时刻、同一批读到的 1C32/1C33 计数器。与 sm2_diagnostic/sm3_diagnostic
     * 的区别只在坐标：那两个在停机后读，混了退出与状态转换期间的事件；这两个读在
     * 首次不符当下，是"驱动器自己数到的同步违例"唯一一次能和 AL 码对齐的读数。
     * read_succeeded = false 表示这次没读到，而不是读到零。
     */
    emaster_sync_diagnostic_t first_mismatch_sm2;
    emaster_sync_diagnostic_t first_mismatch_sm3;
    /*
     * 报告里那一个"这一轴到底是什么 AL 码"的结论，以及它是从哪个坐标选来的。
     *
     * 为什么要有 origin。整个会话会在四个时刻各读一次逐轴 AL（首次计数不符、停机入口、
     * 安全停机前、请求回 INIT 之后），它们不一定都读得到。分类器要判"哪几轴不应答"
     * 就得知道"这个 0 是轴不应答，还是这一次压根没读到"——没有 origin，这两件事在报告里
     * 长得一模一样，而 0 恰好又是两种情形的同一个编码。这正是仓库里反复踩的那个坑。
     *
     * 只存"选了哪一个 + 从哪来"：文本在写出报告时用 emaster_al_status_describe() 解码，
     * 于是码表在本文件之外只有一个调用者，报告结构里也不留字符串。
     */
    uint16_t al_status_code_decoded;
    uint8_t al_status_code_origin;   /* emaster_al_origin_t */
    /*
     * 0x603F（CiA 402 error code）的结论与来源。读数可能来自运行期观测线程的慢速
     * 轮询、停机终态诊断，或 SAFE-OP 时的读回；三者何者先有可信读数就取谁。
     */
    uint16_t drive_error_code_decoded;
    uint8_t drive_error_code_origin; /* emaster_drive_error_origin_t */
    emaster_position_scale_t position_scale;
    /*
     * 从站自己答的换算（608F/6091）。与上面那个生效值分开存：生效值可能来自设备档声明，
     * 而"设备报了什么"本身就是一条要给人看的事实。
     *
     * 为什么必须有这一笔：驱动器会把减速比报错（台架从站 1 报 6091=28000，实测真值 28）。
     * 声明压过自报是为了让轴按对的比例动，不是为了把自报抹掉——只看生效值，看报告的人
     * 就分不出"这次是设备在说谎"还是"人把档写错了"，而这两件事的处置完全不同。
     * source 在 DEVICE/NONE 之间取值，同时承担"设备答了没有"。
     */
    emaster_position_scale_t device_position_scale;
    /* P4.4: 错误计数器（0x0300-0x0313），周期内 FPRD 读取。
     * RXERR 0x0300 起 8 字节（4 端口 + 4 保留），FRXERR 0x0308 起**4 个单字节**。 */
    bool error_counters_read;
    uint8_t rx_error_counter[8];
    uint8_t forwarded_rx_error_counter[4];
    uint8_t ecat_processing_unit_error_counter;
    uint8_t pdi_error_counter;
    uint8_t pdi_error_code;
    /*
     * ESC 0x0310 起，每端口一个字节：断链计数。上面三个计数器说的是"链还在、
     * 帧被收坏"，只有它说"链断过"。error_counters_read=false 时不更新。
     *
     * 它是**上电以来**的累计值，不是本周期的：清零要靠 ESC 复位。所以非零不等于
     * "这一轮掉过链"——现场接拔线缆也会加。本轮掉没掉，看 first 到当前值的差。
     */
    uint8_t lost_link_counter[4];
    uint8_t lost_link_counter_first[4];
    bool lost_link_counter_first_valid;
    /*
     * P8.4: ESC 的两个看门狗寄存器，进 OP 后各读一次（原始值，不换算）。
     *
     * 0x0400 是 ESC DL Control，0x0420 是 Watchdog Time PDI —— 驱动器判"过程数据
     * 没按时到"用的就是后者，AL 0x001A 的门槛由它决定。全树（含 external/SOEM）
     * 此前零引用，也就是说实际生效的是**ESC 的上电默认值**，既不是主站选的，也从
     * 没读回来核对过。单位与期望值要靠驱动器手册/ESI 比对，所以这里刻意只存原始值，
     * 不在报告里做可能出错的换算。
     */
    bool esc_registers_read;
    uint16_t esc_dl_control;
    uint16_t esc_watchdog_pdi;
    /*
     * P4.3 的 SDO 慢速通道暂存字段（sdo_*_read / sdo_*_200b** / sdo_read_count /
     * sdo_read_time_us）已删除。它们存在的唯一理由是"观测线程写、周期线程加锁抄一遍"，
     * 而那把锁正是实时路径上唯一一处无界等待。慢速量现在由观测线程发布到
     * emaster_observation_slow_t 快照，停机时一次性回填到下面这几个字段。
     */
    /* P2.5: 轴级故障恢复 */
    emaster_axis_status_t axis_status;
    bool fault_isolated;               /* 此轴已隔离，不影响其他轴 */
    uint64_t fault_cycle;              /* 故障发生的交换号（session->exchange，不是 report->cycle_count） */
    emaster_control_session_status_t fault_reason; /* 故障原因 */
    /*
     * P12.17: 上面四个字段原先只在 AXIS_ISOLATION 策略下才被赋值，而默认策略是
     * 全局停机，于是"这一轮到底是不是走了隔离"在报告里读不出来；判定当下的状态字
     * 也没有留，看不出驱动器是故障位还是状态机掉出了 OP。fault_recorded 把这个
     * 空缺补上：它与 fault_cycle==0（"没记过"）同义，但显式写出来才不会让读者
     * 去猜 0 号交换与"没有故障"的区别。
     */
    bool fault_recorded;
    uint16_t fault_status_word;        /* 记录故障那一刻的 6041 原始值 */
    /*
     * P12.17: 每轴各自的"首次越界"坐标。
     *
     * 现场环（cycle_trace）回答不了这个问题：它是**每会话一条**记录、只有最后 64 拍，
     * 而且入环点在交换函数内部、逐轴解码之前，所以环里的状态字还是上一拍的。要问
     * "轴 3 是在第几拍开始不在 Operation Enabled"，需要的是每轴一条、全会话有效、
     * 且写在解码之后的记录——就是下面这几组。
     *
     * enable_lost 以"该轴已经进过一次 Operation Enabled"为前提：使能阶段本来就不是
     * Operation Enabled，不设这个前提的话每根轴的第 0 拍都会命中。
     */
    bool enable_lost_seen;
    uint64_t enable_lost_exchange;
    uint16_t enable_lost_status_word;
    bool fault_bit_seen;
    uint64_t fault_bit_exchange;
    uint16_t fault_bit_status_word;
    bool warning_bit_seen;
    uint64_t warning_bit_exchange;
    uint16_t warning_bit_status_word;
    bool internal_limit_seen;
    uint64_t internal_limit_exchange;
    uint16_t internal_limit_status_word;
    /*
     * P12.17: 运行期的驱动器 603F。
     *
     * 它和 drive_diagnostic.cia402_error_code 不是一回事：后者会被停机诊断在
     * flush_slow 之后覆盖（session_observer.c 成功即无条件写），所以那份值回答的是
     * "停机那一刻驱动器报什么"，而"运行期有没有报过错"要看这三个字段。age_ns 沿用
     * P11.8 的约定：没有它，0x0000 与"整场没读到"长得一样。
     */
    uint16_t runtime_error_code;
    bool runtime_error_code_read;
    uint64_t runtime_error_code_age_ns;
    /*
     * P12.41: 驱动器**自己报的**目标位置（0x607A，慢速遥测周期性读回）。
     *
     * 与上面那个 target_position 必须分得开：target_position 是主站写进过程映像的值，
     * 主站永远知道自己写了什么，它证不了驱动器把那串字节收下并用起来了。"八轴里有一根
     * 纹丝不动、而主站明明把目标扫过了全行程"这种情况，两条一对比才切得开：
     *   读回跟着指令一起扫 ⇒ 目标到了驱动器，是它不执行（功率级/使能/电机侧）；
     *   读回一直是旧值     ⇒ 值在过程映像到驱动器应用之间断了，与电机无关。
     * age_ns 沿用 P11.8 的"读到过没有 + 多久以前"约定，且是**字段级**的：这一条
     * 读失败留下的旧值，与"驱动器一直保持着旧值"是同一个形状，没有年龄就分不开。
     */
    int32_t target_position_readback;
    bool target_position_readback_read;
    uint64_t target_position_readback_age_ns;
    emaster_dc_axis_result_t dc;
    /* 每个物理从站单独保存周期时序统计，传播延迟不能在多轴间混合。 */
    emaster_cyclic_timing_stats_t timing;
    /* 退出周期后、切换诊断状态前的 AL 快照，不冒充故障发生瞬间的状态。 */
    uint16_t shutdown_al_state;
    uint16_t shutdown_al_status_code;
    /*
     * 四个 AL 坐标各自的**读取伴随位**。
     *
     * 没有它，state==0 有两种读法：轴不应答，或这一段压根没跑到（字段留在零初始化
     * 值上）。控制台文本分得开（"AL没读回来(state=0)"是照着当前这一段的读数打的），
     * 但**报告里分不开**——而 0 恰好是两种情形的同一个编码。分类器要判"哪几轴不应答"
     * 就必须有这一位，否则会把"没读到"判成"不应答"。位在各自那次 ecx_readstate()
     * 之后立刻置真，语义是"这一次读过，值是该轴的回答或缺席"。
     */
    bool shutdown_al_read;
    bool shutdown_entry_al_read;
    bool shutdown_pre_stop_al_read;
    bool shutdown_exit_al_read;
    /*
     * 停机序言的两个附加 AL 坐标：刚进入停机（应力来自周期运行）与发出第一个安全
     * 停机帧之前（应力来自序言阻塞）。只靠第三个坐标无法区分"周期运行中掉出 OP"和
     * "序言里停机数据流中断导致掉出 OP"，而两者的修法完全相反。
     */
    uint16_t shutdown_entry_al_state;
    uint16_t shutdown_entry_al_status_code;
    uint16_t shutdown_pre_stop_al_state;
    uint16_t shutdown_pre_stop_al_status_code;
    /*
     * 第四个坐标：已经广播过"全体回 INIT"之后、关总线之前的那一次读数。前三个坐标
     * 都拍在"主站叫它们回 INIT 之前"，所以它们答不了"主站退出后驱动器在哪一态"——
     * 2026-09-28 用户连着两轮在台架上看到"电机没有退出 OP"，而报告里没有任何一条
     * 读数能证实或证伪。这一条就是那个读数。
     */
    uint16_t shutdown_exit_al_state;
    uint16_t shutdown_exit_al_status_code;
    /*
     * 停机诊断里读的 CiA 402 状态字与故障码（0x6041 / 0x603F，走邮箱）。
     *
     * **这是"驱动器在不在使劲"的唯一通道。** AL 状态是 ESC 那一层的：它掉到 INIT 之后
     * 邮箱就关了，主站从此问不到驱动器自己的状态 —— 而操作员在现场摸得到电机还在保持。
     * 2026-10-08 实测：AL=INIT 的同时，12 台驱动器的 0x6041 全是 0x1237（Operation
     * Enabled + Voltage enabled），即**两层不同的东西同时成立**。报告里此前只有 ESC
     * 那一层，所以操作员"电机还在 OP"的观察几个月都无法被证实或证伪。
     *
     * 读的位置在停机序言的诊断块里（session_shutdown.c）：那里过程数据输出已经停止、
     * 邮箱还活着，且本来就有一批 SDO 要读 —— 不额外制造周期空洞。**若读在更早的位置，
     * 12 台 x 2.7 ms 的邮箱往返会自己把驱动器推出 OP**，那就是仪表制造它要观测的事。
     *
     * read 为假表示"没读到"，与读到的 0 必须分得开：0x0000 在状态字里是有含义的值。
     */
    uint16_t shutdown_statusword;
    bool shutdown_statusword_read;
    /*
     * 写"禁用电压"（控制字 0x6040 = 0x0000）之前读到的状态字。
     *
     * 与上面的 shutdown_statusword（写之后）配成一对：只有这一对能回答
     * "主站退出时驱动器是不是还使能着"，而这正是几个月来反复出现、报告里一直
     * 证实不了的那件事。
     */
    uint16_t shutdown_statusword_before;
    bool shutdown_statusword_before_read;
    /*
     * 主站接手时驱动器的状态字，以及在这一刻发出的禁用（0x6040 = 0x0000）。
     *
     * 与停机侧那一对同一个道理，只是时机相反：主站启动时对从站的既有状态不做任何
     * 判断，ecx_config_init 一上来就发 INIT->PRE-OP 请求，把从站从任何状态（包括 OP）
     * 拉回来 —— 而那一刻过程数据就停了。若驱动器此刻是 CiA 402 的 Operation enabled，
     * 它会带着使能、在"没有目标、也没有被明确禁用"的状态下，等主站走完
     * PRE-OP -> SAFE-OP -> OP 这一整段（控制字要到 OP 才发得出去，SAFE-OP 下输出不生效）。
     *
     * 所以在 PRE-OP 配置一开始，用邮箱先读状态字、再写一次权威禁用。
     * **能用邮箱送的命令，就不依赖过程数据那条会断的通道。**
     */
    uint16_t startup_statusword;
    bool startup_statusword_read;
    bool startup_disable_written;
    /*
     * 写完禁用之后**再读一次**的状态字。只看写调用的返回值不够：写成功而驱动器
     * 没照做，是这里真正要抓的形状。2026-10-08 就因为缺这一条，我把"写过"当成了
     * "生效了"，而当时环上最后两席的邮箱操作整段失败、那两台一直使能着。
     */
    uint16_t startup_statusword_after;
    bool startup_statusword_after_read;
    /*
     * 权威禁用写进去了没有。走的是邮箱（SDO），不依赖 PDO。
     *
     * 2026-10-08 之前，主站的禁用只走 PDO（安全停机那条周期交换），而从站一旦掉出 OP
     * 那条命令就到不了它 —— 驱动器保持着最后一次收到的"使能"，功率级继续带电。
     * **不能用周期通道去送"停止周期通道"的命令**，这是一条安全缺陷，不是记录缺失。
     */
    bool shutdown_disable_written;
    uint16_t shutdown_error_code;
    bool shutdown_error_code_read;
} emaster_control_session_axis_result_t;

/*
 * 一个传感器从站的本轮结果。
 *
 * 只保留"它有没有数据、数据在哪"：传感器没有状态机、没有目标，所以没有使能/
 * 停机判据这类字段。通信健康（WKC）仍走全局计数——传感器掉线按轴故障处理，
 * 这是已定的产品口径，不是遗漏。
 */
typedef struct
{
    uint16_t position;
    uint32_t input_bytes;
    size_t input_offset_bytes;
    bool process_map_match;
    bool identity_match;
    bool dc_configured;
    bool sync0_active;
    uint32_t observed_cycle_ns;
    uint16_t observed_assign_activate;
    /*
     * 载荷里的时标字段（按 PDO 映射里的名字找到的，例如 system_time）。
     * -1 表示这套映射里没有可用的时标 —— 那时无法判断"这拍有没有新样本"。
     */
    int16_t payload_timestamp_offset;
    uint32_t last_payload_timestamp;
    bool has_payload_timestamp;
    /* 连续两拍时标相同的次数：样本没更新，但数据看起来是"有效"的。 */
    uint64_t stale_sample_count;
} emaster_control_session_sensor_result_t;

/*
 * 周期时序越界的分档计数与最长连续段。
 *
 * 为什么要有它。报告此前只有极值（tail_max_*）与最长连续段（且只覆盖 sync0 迟到），
 * 而"晚拍是偶发还是在恶化"这个问题极值答不了：一次 72 us 的晚发会把最大值顶上去并
 * 一直挂着，此后无论运行多健康都不再变化；反过来，最大值不变也可能是每一拍都在轻微
 * 越界。2026-10-08 实测到的两种失败机制（发晚、收包超时）都落在这个盲区里。
 *
 * 分档边界是**测量粒度，不是判定阈值**：报告里会把边界值一并印出，任何读的人都能
 * 不看源码解释每一档。档数固定 4，占用是常数。
 */
#define EMASTER_TIMING_EXCURSION_BUCKETS 4U

typedef struct
{
    /*
     * 发帧晚点的累计拍数。边界（含下界，递增）10 / 25 / 50 us，第 4 档为 > 50 us。
     * 第 0 档因此是"小于 10 us"——正常周期（实测约 3 us）落在这一档。
     */
    uint64_t send_late_buckets[EMASTER_TIMING_EXCURSION_BUCKETS];
    /*
     * 收包段耗时的累计拍数。边界 150 / 200 / 250 us，第 4 档为 > 250 us。
     * 250 us 就是 frame_timeout_us 的默认值（cycle_ns/4），所以落在第 4 档的周期
     * 多半就是超时周期。
     */
    uint64_t receive_buckets[EMASTER_TIMING_EXCURSION_BUCKETS];
    /*
     * sync0 裕量的累计拍数。边界**递减**（越低越坏）150 / 100 / 50 us，
     * 第 4 档为 < 50 us。裕量为负意味着本周期输出对驱动器已经迟到。
     */
    uint64_t margin_buckets[EMASTER_TIMING_EXCURSION_BUCKETS];
    /*
     * 最长连续越界段（拍）与段末的交换号。越界的定义：发晚 > 25 us、收包 >= 200 us。
     * 取"连续"而不是累计，是因为驱动器的容忍也是按连续算的（攒满 6 次 SM 事件丢失
     * 才掉出 OP），散落的单次越界与连续越界对它的意义完全不同。
     */
    uint64_t send_late_max_consecutive;
    uint64_t send_late_max_exchange;
    uint64_t receive_slow_max_consecutive;
    uint64_t receive_slow_max_exchange;
    /* 当前段长度。只用于累计，不印进报告。 */
    uint64_t send_late_run;
    uint64_t receive_slow_run;
} emaster_timing_excursions_t;

/*
 * 周期现场环的容量（滚动窗口，只留最近这些拍）。
 *
 * 原先是 64 拍 = 64 ms。2026-10-08 的空转轮里，首个不符之后系统又跑了 9573 拍才中止，
 * 收尾时环里只剩最后 64 拍——离异常已经 9.5 秒，什么也说明不了。异常**之前**那一半由
 * 下面的窗口负责；这一份留给"会话因别的原因结束时，最后几拍发生了什么"。
 */
#define EMASTER_CYCLE_TRACE_CAPACITY 200U

/*
 * 首次异常前后的窗口：前 PRE 拍 + 异常那一拍 + 后 POST 拍。
 *
 * 为什么是 200：1 ms 周期下 200 拍 = 200 ms，够覆盖一次掉出 OP 的完整过程（驱动器攒满
 * 6 次 SM2 事件丢失才掉出，最慢也在几十毫秒量级），也够看出"谁先动、谁是果"。
 * 再长收益递减，而每一拍都要写进报告。
 */
#define EMASTER_CYCLE_TRACE_PRE_CAPACITY 200U
#define EMASTER_CYCLE_TRACE_POST_CAPACITY 200U
#define EMASTER_CYCLE_TRACE_WINDOW_CAPACITY \
    (EMASTER_CYCLE_TRACE_PRE_CAPACITY + 1U + EMASTER_CYCLE_TRACE_POST_CAPACITY)

/* 周期现场样本的标志位。截止超时不在其中：它由报告里带交换号的标量单独记录。 */
#define EMASTER_CYCLE_TRACE_FLAG_WKC_MISMATCH 0x0001U
#define EMASTER_CYCLE_TRACE_FLAG_ERROR_COUNTER_READ_FAILED 0x0002U

/*
 * 一个周期的一条现场记录。报告此前只有整段运行的极值和直方图：1.077 ms 的往返、
 * 103 µs 的发送迟到、45 µs 的 SYNC0 裕量都没有交换号坐标，周期尾部也没有分成
 * 收包 / 邮箱推进 / 3×FPRD(0x0300) 三段（而 timing 的 round_trip 正好把后两段
 * 都算了进去）。于是"驱动器在那几个周期里到底有没有按时拿到数据"无法从报告回答。
 */
typedef struct
{
    uint64_t exchange;
    int32_t wkc;
    uint32_t flags;
    uint32_t send_duration_ns;
    uint32_t receive_duration_ns;
    uint32_t mailbox_duration_ns;
    uint32_t error_counter_duration_ns;
    int32_t send_lateness_ns;
    int32_t sync0_margin_ns;
    /*
     * 本周期与上一周期发帧之间的实际间隔。放进现场环是为了让掉出 OP 之前那 64 个周期
     * 能直接读出"驱动器看到的帧距"——只记主站内部分段的话，整周期跳发这种故障在
     * 现场里完全没有痕迹。
     */
    uint32_t frame_interval_ns;
} emaster_cycle_trace_sample_t;

/*
 * 环形覆盖的周期现场，外加异常前后的一个窗口。
 *
 * 会话结束时环里是最后 EMASTER_CYCLE_TRACE_CAPACITY 拍。首个 WKC 不符当下打开窗口，
 * 把不符**之前**已经入环的那些拍整份搬进来，此后每拍继续追加，直到收满"之后"的
 * POST 拍为止。
 *
 * 为什么"之后"也要收：只有一个"之前"的副本时，异常之后那段的形状完全不可见，而
 * "谁先动"恰恰要靠它——驱动器掉出 OP、主站判超限、错误计数器读失败，这几件事在异常
 * 之后各自晚若干拍发生，先后顺序就是因果方向。此前这一段会被后续周期覆盖掉。
 */
typedef struct
{
    emaster_cycle_trace_sample_t samples[EMASTER_CYCLE_TRACE_CAPACITY];
    size_t sample_count;
    size_t write_index;
    bool mismatch_present;
    uint64_t mismatch_exchange;
    int mismatch_wkc;
    /* 窗口：前 PRE 拍 + 异常那一拍 + 后 POST 拍，按时间顺序。 */
    size_t window_count;
    /* 异常那一拍在窗口里的下标。窗口没满时它同样是有效下标，不是估算。 */
    size_t trigger_index;
    /* 首次不符后置真；此后每拍追加，收满即止——再收就要丢最前面的"之前"那些拍。 */
    bool window_open;
    emaster_cycle_trace_sample_t window[EMASTER_CYCLE_TRACE_WINDOW_CAPACITY];
} emaster_cycle_trace_t;

/* 首次周期失败只写一次，后续停机交换不能改变其 WKC、阶段和交换号。 */
typedef struct
{
    bool present;
    emaster_control_session_status_t status;
    emaster_audit_phase_t phase;
    uint64_t exchange;
    bool wkc_available;
    int wkc;
    int64_t dc_time_ns;
} emaster_cycle_failure_t;

/* 运行时故障现场记录的轴数上限，与过程映像和外部目标缓冲保持一致。 */
#define EMASTER_RUNTIME_FAILURE_MAX_AXES 16U
/* 报告的传感器段容量：与拓扑生成器的 EMASTER_TOPOLOGY_SENSORS_CAPACITY 一致。 */
#define EMASTER_CONTROL_SESSION_MAX_SENSORS 16U

/*
 * 首次运行时故障现场。first_cycle_failure 只覆盖周期交换自身的失败；多轴协调器、
 * 轴健康检查和使能确认发现的故障走 latch_failure 那条路径，此前不留下任何现场，
 * 事后只能从一句笼统的失败消息反推。这里在首次锁存时抓一次快照。
 *
 * coordinator_status 是判据的核心：非零（非 MULTIAXIS_OK）表示故障由协调器拒绝整帧
 * 引起，此时协调器已把全部输出清零，所以所有轴的 state_known 都为假；为零则说明
 * 故障来自其后的轴健康检查（该轴 state_known 为假）或使能确认（voltage_enabled 为假）。
 * status_words 是喂给协调器的原始状态字，不被清零，据此可以定位是哪一轴解不出来。
 *
 * 这些数组只在前 axis_count 项有效，超出部分保持零值。
 */
typedef struct
{
    bool present;
    emaster_control_session_status_t status;
    uint64_t cycle_count;
    uint64_t exchange;
    /* 多轴协调器的最后一次判定，取值见 emaster_multiaxis_status_t。 */
    int coordinator_status;
    /*
     * 故障那一刻环上实扫到的从站数（ecx_config_init 的返回）。-1 = 故障发生在扫描之前。
     *
     * axis_count 是**配置**的轴数，这一列是**实扫**的从站数；两个数并排，读者才分得开
     * "环上少站"与"身份或 PDO 不符"——否则两者都只是 TOPOLOGY_MISMATCH 那一句。
     */
    int32_t bus_slave_count;
    size_t axis_count;
    uint16_t status_words[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    uint16_t control_words[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    emaster_cia402_state_t observed_states[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    bool state_known[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    bool fault_present[EMASTER_RUNTIME_FAILURE_MAX_AXES];
} emaster_runtime_failure_t;

/*
 * 停机序言的分段计时。停机序言（最后一次周期交换 → 第一条安全停机帧）期间不发送任何
 * 过程数据，驱动器靠过程数据的连续性维持 OP：窗口超过同步容差就以 AL 0x1A 掉出 SAFE-OP，
 * 之后停机帧再正确也无效。2026-09-15 四轴 12 臂实测的缺口是 1.0 ms（通过）对 5.0～6.0 ms
 * （失败），而 join 只占 0.25～1.93 ms，主项在 join 之外的序言工作里——两次 AL 快照
 * （各自一次 ecx_readstate）加审计收尾。只量总缺口无法判断该砍哪一段，所以逐段打点。
 *
 * 所有 mark_* 都是相对序言起点的纳秒数（起点 = 最后一次周期帧的发送结束时刻）；
 * start_valid 为假时全部保持 0，表示本轮没有可用的起点，不是"耗时为零"。
 */
typedef struct
{
    bool start_valid;
    /* 本轮是否走 EMASTER_SHUTDOWN_FAST 快路径（不把两次 AL 快照放进断供窗口）。 */
    bool fast_mode;
    /*
     * 本轮是否走 EMASTER_SHUTDOWN_INLINE_PROLOGUE：序言融进周期，边发帧边准备。
     * 置位时下面这组 mark_* 一律不取（保持 0 = 没测到）：序言工作发生在帧与帧之间，
     * 不是断供窗口的一部分，按缺口原点记只会得到一堆贴着 0 的数。序言本身有多长、
     * 发了几帧，看 inline_drain_ns / inline_drain_cycles；断供窗口仍然只看
     * result.shutdown_prologue_gap_ns（它的含义在两种模式下相同）。
     */
    bool inline_mode;
    /* inline 模式下序言的总长与发包数：从最后一条周期帧到序言做完，中间一直有帧。 */
    uint64_t inline_drain_ns;
    uint64_t inline_drain_cycles;
    uint64_t mark_after_entry_al_ns;
    uint64_t mark_after_join_ns;
    uint64_t mark_after_pre_stop_al_ns;
    uint64_t mark_after_audit_ns;
    /* 第一条安全停机帧的发送结束时刻；有值时等于 result.shutdown_prologue_gap_ns。 */
    uint64_t mark_first_safe_frame_ns;
    /* 两次 ecx_readstate 快照自身的耗时，用来验证"快照是缺口主项"这个猜测。 */
    uint64_t entry_al_read_ns;
    uint64_t pre_stop_al_read_ns;
    /*
     * 序言起点的 CLOCK_MONOTONIC 绝对值。上面所有 mark_* 都以它为 0，而停机首拍仪表
     * （见 emaster_shutdown_attempt_t）记的是时钟线程自己的绝对时刻；两边要放在同一条
     * 时间轴上比，得有一个公共原点。
     */
    uint64_t origin_monotonic_ns;
} emaster_shutdown_prologue_t;

/*
 * 停机循环的逐周期现场。停机循环最多跑 max_cycles（EC_TIMEOUTSTATE / 周期）拍，而值得看
 * 的是开头几拍：12 臂实测里四轴在"安全停机前"仍为 OP，掉出只可能发生在循环内部，报告
 * 里却只有循环前后的两个坐标。环保留前 EMASTER_SHUTDOWN_CYCLE_CAPACITY 拍（覆盖掉出
 * 那一刻），另存最后一拍（循环跑到超时的情形）。全部只写内存，循环里不做 I/O。
 */
#define EMASTER_SHUTDOWN_CYCLE_CAPACITY 24U

/*
 * 停机首拍"这一拍为什么这么久"的定位仪表。
 *
 * 2026-09-15 正式批次实测：从"审计收尾后"到第一条安全停机帧之间稳定地跑掉 3.7～4.0 ms，
 * 而这段里唯一的阻塞点是 emaster_cycle_clock_wait 的 clock_nanosleep——周期时钟在这一拍
 * 里要么等了一次重新对齐后的边界，要么主线程在进入交换之前就停了。两种解释的修法完全
 * 不同，光看总缺口分不开，所以记四个时刻：
 *
 *   begin_ns      这一拍开始（控制器步进之前）的时刻
 *   deadline_*    进入这次交换之前 / 交换返回之后，周期时钟自己认的下一个发送边界
 *   end_ns        交换返回的时刻
 *
 * 三点连读就能定性：begin 到 end 之间的空档若全在交换里，说明是等待（看 deadline 前后
 * 跳了几个周期）；若 begin 本身就已经离序言起点很远，说明是交换之前的停顿。
 * 前 EMASTER_SHUTDOWN_ATTEMPT_CAPACITY 拍都记：第 0 拍可能是被整周期跳发的那一拍
 * （交换号不推进），第一条真正发出去的停机帧在下一拍。
 *
 * 所有时刻都是 CLOCK_MONOTONIC 绝对值；换算成相对序言起点的位置要用
 * shutdown_prologue.origin_monotonic_ns。
 */
#define EMASTER_SHUTDOWN_ATTEMPT_CAPACITY 2U

/*
 * P9.2: SOEM 错误环里的事件。
 *
 * 先纠正一处旧说法：环里装的**不是**"状态变化和超时"，而是邮箱协议层的错误——
 * SDO/SoE abort、意外回帧、无响应、邮箱错误响应、紧急报文（入队点见
 * external/SOEM/src/ec_main.c 的 ecx_SDOerror / ecx_mbxerror / ecx_mbxemergencyerror
 * 等）。AL 状态变化、WKC 短计、整帧未回从不入环，那几类主站自己记得更全。
 *
 * 它的价值在于：主站能触发的这一类（运行期观测线程的 SDO 读、停机诊断 SDO 读）
 * 此前只有审计里"成功/失败"一个 bool，没有时刻也没有 abort 码。环里有 Time
 * （SOEM 用 CLOCK_REALTIME，与报告 started_at 同源）、Slave、Index/SubIdx、AbortCode。
 *
 * 容量 16：这是一条异常路径，不是流量路径。超出的进 soem_error_dropped_count。
 */
#define EMASTER_SOEM_ERROR_CAPACITY 16U

typedef struct
{
    /* 取出这条错误时，会话已经推进到第几次交换；0 表示发生在周期开始之前。 */
    uint64_t exchange;
    /* SOEM 记的墙上时间（CLOCK_REALTIME，纳秒），与报告 started_at 同源可对齐。 */
    uint64_t time_unix_ns;
    uint16_t slave;
    uint16_t index;
    uint8_t subindex;
    /* ec_err_type：0=SDO_ERROR 1=EMERGENCY 3=PACKET_ERROR 8=SOE_ERROR 9=MBX_ERROR … */
    uint8_t etype;
    int32_t abort_code;
    uint16_t error_code;
    /* AbortCode 只在 SDO 类错误上有效；紧急报文/包错误走 ErrorCode。 */
    bool abort_code_valid;
} emaster_soem_error_event_t;

typedef struct
{
    uint64_t begin_ns;
    uint64_t deadline_before_ns;
    uint64_t deadline_after_ns;
    uint64_t end_ns;
    /* 交换返回后的交换号：与 begin 前的差就是这一拍到底有没有发出帧。 */
    uint64_t exchange_after;
    int32_t exchange_status;
    /* 周期时钟的 PI 状态，用来判断跳发幅度是不是被修正量放大过。 */
    int64_t correction_ns;
    int64_t phase_error_ns;
} emaster_shutdown_attempt_t;

typedef struct
{
    uint64_t exchange;
    int32_t wkc;
    /* 本拍停机交换的返回码（emaster_control_session_status_t）；非 0 即本拍中止停机循环。 */
    int exchange_status;
    bool all_axes_safe;
    /*
     * 本拍的逐轴状态字是否已经由本拍的回帧解码过。交换失败而提前返回的那一拍，
     * 状态字仍是上一拍的值，此时为假——否则会把上一拍的状态当成这一拍的现场。
     */
    bool axes_decoded;
    size_t axis_count;
    uint16_t status_words[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    uint16_t control_words[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    /* 解码失败（status word 解不出 CiA402 状态）的轴，标量状态列无效，看 states_known。 */
    uint8_t cia402_states[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    bool states_known[EMASTER_RUNTIME_FAILURE_MAX_AXES];
} emaster_shutdown_cycle_sample_t;

typedef struct
{
    /* 停机循环实际跑了多少拍（含未入环的中止拍）。 */
    uint64_t cycle_total;
    size_t sample_count;
    emaster_shutdown_cycle_sample_t samples[EMASTER_SHUTDOWN_CYCLE_CAPACITY];
    bool last_valid;
    emaster_shutdown_cycle_sample_t last;
    /*
     * 循环内首次 WKC 不符当下的 AL 快照：把"驱动器什么时候掉出 OP"钉到周期粒度。
     * 这次读取本身要占断供窗口的时间，耗时记账在 mismatch_al_read_ns 里，读数要扣掉它。
     */
    bool mismatch_al_read;
    uint64_t mismatch_al_read_ns;
    uint64_t mismatch_al_exchange;
    size_t mismatch_al_axis_count;
    uint16_t mismatch_al_state[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    uint16_t mismatch_al_status_code[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    /* 交换前就中止的拍（控制器步进或过程映像更新失败）：没有帧，也没有现场可记。 */
    bool aborted_before_exchange;
    size_t aborted_axis;
    int aborted_stage;
    size_t attempt_count;
    emaster_shutdown_attempt_t attempts[EMASTER_SHUTDOWN_ATTEMPT_CAPACITY];
} emaster_shutdown_cycle_trace_t;

/*
 * 停止观测线程时的相位现场。join 的耗时是双峰的（12 臂实测 ≤0.806 ms 全通过、
 * ≥0.935 ms 全失败），而观测线程只在固定检查点看停止标志：睡眠片的边界、每次邮箱读的
 * 入口、以及读返回之后。所以 join =（标志落下 → 被看见）+（看见 → 线程退出）。
 *
 * 两个坐标都要：
 * - stop_phase 是"标志落下那一刻"线程在做什么：它由当前相位的起点反推（标志时刻落在
 *   当前相位区间内才算数，否则记 UNKNOWN，不猜）。多等一个睡眠片与"卡在解算/日志 I/O 里"
 *   是两种完全不同的修法。
 * - stop_site 是"在哪一类检查点上被看见"，与 stop_phase 不同：相位是事实，检查点是机制。
 */
#define EMASTER_OBSERVER_PHASE_UNKNOWN 0
#define EMASTER_OBSERVER_PHASE_READ 1    /* 邮箱往返中（含同步探针的读） */
#define EMASTER_OBSERVER_PHASE_SAMPLE 2  /* 解算并写样本，含每 20 次的 stderr 日志 */
#define EMASTER_OBSERVER_PHASE_SLEEP 3   /* 睡眠片中（含探针段的轮间） */

#define EMASTER_OBSERVER_STOP_SITE_SLEEP 0
#define EMASTER_OBSERVER_STOP_SITE_MAILBOX 1
#define EMASTER_OBSERVER_STOP_SITE_BETWEEN 2

typedef struct
{
    /* 主线程置停止标志的时刻（join 计时的起点与之相差一次 clock_gettime）。 */
    uint64_t stop_flag_ns;
    /* 标志落下那一刻观测线程的相位与相位起点（见上面的 PHASE_*）。 */
    int stop_phase;
    uint64_t stop_phase_begin_ns;
    /* 观测线程第一次看见标志的时刻、在哪类检查点上看见、当时在处理哪一轴。 */
    uint64_t stop_seen_ns;
    int stop_site;
    size_t stop_axis;
    uint64_t stop_iteration;
    /* 看见标志的时刻 → 循环退出 → 线程函数返回。差值就是线程收尾自身的开销。 */
    uint64_t loop_exit_ns;
    uint64_t exit_ns;
    /* 整轮的规模与极值：读次数、单次邮箱往返最大耗时、单轮最大耗时。 */
    uint64_t iteration_count;
    uint64_t read_count;
    uint64_t read_max_ns;
    uint64_t read_last_ns;
    uint64_t iteration_max_ns;
    /* 观测线程当前相位与正在处理的轴（只有它自己写，停机后主线程才读，无需加锁）。 */
    int phase;
    uint64_t phase_begin_ns;
    size_t current_axis;
} emaster_observer_stop_trace_t;

/*
 * 收尾时一次性抓的各线程调度累计值（/proc/self/task/<tid>/schedstat）。
 * wait_ns 是"在运行队列上等着被调度"的累计时间，正是同优先级 SCHED_FIFO 线程互相
 * 遮挡的度量；只在停机之后读，不在任何实时窗口内。
 */
#define EMASTER_THREAD_SCHEDSTAT_CAPACITY 8U

typedef struct
{
    uint32_t tid;
    int policy;
    /*
     * 内核的**原始**优先级，不是 schedule_priority。对 SCHED_FIFO/SCHED_RR，
     * 内核按 `99 - sched_priority` 存，所以配置里的 80 在这里读出来是 19。
     * 保持原值不换算：换算公式对 SCHED_OTHER 不成立，而这一列的价值恰恰是
     * 它跟内核说的话一字不差。要对照配置就读成 `99 - priority`。
     */
    int priority;
    /*
     * 亲和掩码（/proc/self/task/<tid>/status 的 Cpus_allowed_list，形如 "11" 或
     * "0-11"）。policy/prio 说得清调度策略，说不清"绑没绑上、绑在哪个核"，而部署
     * 的 realtime.required 为假时绑定失败是允许继续运行的——那种轮次里，这一列是
     * 报告内唯一能证明线程实际跑在哪些核上的东西，且它是内核的实况而非进程自述。
     */
    char cpus_allowed[64];
    uint64_t exec_ns;
    uint64_t wait_ns;
    uint64_t switches;
} emaster_thread_schedstat_t;

/*
 * 观测通道的自证段。
 *
 * 存在的理由与 shutdown_prologue 里的 fast_mode/inline_mode 完全一样：一轮 A/B 结果
 * 必须能在报告里自证走的是哪条臂，而不是靠命令行复述或日志。除此之外，这里还留下
 * "发布这一行到底贵不贵"的直接证据——发布发生在周期线程内，它的成本属于控制回路，
 * 不该只存在于离线自测的结论里。
 *
 * 为什么不记分位数：分位要在实时路径上维护直方图或缓存样本，而周期路径上多一个
 * 数据结构的代价比多一条比较大得多。取极值 + 超阈值计数回答的是同一个问题（"贵到
 * 什么程度、超了多少次"），代价是一次比较和一次可能加的加法。台架判据里的分位由
 * 这两条计数与 published_frames 反推，不需要实时期维护。
 */
typedef struct
{
    /* 本轮开关是否打开（EMASTER_OBSERVATION）。关闭时其余字段全为 0。 */
    bool enabled;
    /* 环形缓冲槽数，= 历史窗口的周期数。 */
    uint32_t ring_capacity;
    /* 实际发布出去的帧数。不等于 cycle_count：截止恢复跳发的拍不发帧。 */
    uint64_t published_frames;
    uint64_t first_publish_exchange;
    /* 单次发布（含组帧）的耗时极值与所在交换号。 */
    uint64_t publish_max_ns;
    uint64_t publish_max_exchange;
    /* 阈值 = 周期 / 100，随部署周期伸缩，记下来免得判据随配置漂移。 */
    uint64_t publish_budget_ns;
    uint64_t publish_over_budget_count;
} emaster_observation_report_t;

/* 报告落盘路径的容量上限。定义在这里而不是 run_report.h：报告结构体要用它，
 * 而 run_report.h 反过来包含本头文件。 */
#define EMASTER_REPORT_PATH_CAPACITY 512U

typedef struct
{
    emaster_control_session_status_t status;
    /*
     * 会话的**诊断分类**，在发布报告时由审计侧派生一次（emaster_run_report_classify）。
     * 与 status 分工不同：那个是控制流判决（31 值，冻结、只追加），这个是"到底出了
     * 什么事"的人读桶——一个 status 可能落到多个类（WKC_MISMATCH 就是四个）。
     * 会话本身不写它；总线层不解释分类，只如实填 AL 读数与计数器。
     */
    emaster_error_class_t error_class;
    /*
     * 分类所依据的两项证据，独立于最终落成哪一类，所以"同类别但证据不同"仍分得开。
     * 例如"整帧缺失 + 同步码"的混合事故会落成 LINK_DROPPED，而 evidence_sync 照样为真。
     */
    bool error_class_evidence_no_frame;
    bool error_class_evidence_sync;
    unsigned error_class_silent_axes;   /* 有可信 AL 读数、且完全不应答的轴数 */
    unsigned error_class_sync_axes;     /* 报同步类 AL 码的轴数（0 而 evidence_sync 为真
                                         *  表示同步证据只来自 SYNC0 连续迟到那一支） */
    unsigned error_class_first_silent_axis; /* 1 基轴号；0 = 无 */
    unsigned error_class_first_sync_axis;   /* 1 基轴号；0 = 无 */
    emaster_control_state_t state;
    char interface_name[128];
    /*
     * 本次报告实际落盘的绝对路径，由调用方在发布前填。留空表示调用方没解析。
     *
     * 会话本身不写文件，也没有 CWD 的概念，所以这个字段只能由工具侧填。放在这里
     * 是为了让报告自证位置：相对路径按进程 CWD 解析，从别处启动就会写到别处，
     * 而"写到哪去了"在报告内容里原本看不出任何异常。
     */
    char report_path[EMASTER_REPORT_PATH_CAPACITY];
    /*
     * 本次运行加载的运行时配置指纹（config-runtime 四个 flat 文件的内容，定义见
     * emaster/config/runtime_config_load.h）。报告由此能回答"这份证据是哪份配置跑
     * 出来的"，现场不必再靠人记版本号。
     *
     * valid 单独一位，不让 0 兼任"没加载"：0 是合法哈希值，两种情形必须分得开。
     * 由调用方（工具入口）在加载配置后填入；会话本身不读配置，也不写这两个字段。
     */
    uint64_t config_fingerprint;
    bool config_fingerprint_valid;
    emaster_control_session_axis_result_t *axes;
    size_t axis_count;
    size_t io_map_size;
    uint16_t expected_wkc;
    int actual_wkc;
    uint64_t cycle_count;
    uint64_t process_data_exchange_count;
    bool cycle_deadline_missed;
    /* WKC 错误统计：支持容错分析 */
    uint64_t wkc_error_count;
    uint64_t wkc_consecutive_errors;
    uint64_t wkc_max_consecutive_errors;
    /*
     * 整帧缺失单独计数：actual_wkc <= 0（SOEM 的 EC_NOFRAME，一个回帧都没有）
     * 与"帧回来了但计数短"是两种病——前者是链路/调度侧没有回帧，后者是从站不在 OP
     * 导致少计——混在 wkc_* 里既看不出区别，也不能分别设阈值。阈值见策略配置的
     * no_frame_recovery。
     */
    uint64_t wkc_no_frame_count;
    uint64_t wkc_no_frame_consecutive_errors;
    uint64_t wkc_no_frame_max_consecutive_errors;
    uint64_t wkc_no_frame_first_exchange;
    /*
     * 滑动窗口内的错误峰值，两类各一个。累计阈值现在是"最近 N 毫秒内错 M 次"，
     * 这两个字段回答的是"离阈值还有多远"——没有它们，一次长跑只能事后从
     * wkc_*_count 和运行时长反推错误密度，看不出余量是被慢慢吃掉的。
     */
    uint64_t wkc_short_frame_window_max;
    uint64_t wkc_no_frame_window_max;
    /*
     * WKC 归因字段：**当前不采集**，taken 恒为 false。曾经试过在启动/错误路径读
     * 各从站计数器（0x0300/0x0310/0x0134），会给启动窗口带进整帧缺失，实测进不了
     * OP；要做需要单开一轮、用独立数据报读。字段保留，避免报告 schema 再变一次。
     */
    bool wkc_attribution_taken;
    uint64_t wkc_attribution_exchange;
    uint8_t wkc_attribution_count;
    struct emaster_wkc_attribution_entry {
        uint16_t slave_position;
        uint16_t al_status_code;
        /* bit0=0x0300 读到、bit1=0x0310 读到、bit2=AL 状态码读到。0 表示读失败。 */
        uint8_t read_mask;
        uint32_t invalid_frame_total;
        uint32_t lost_link_total;
        uint32_t invalid_frame_delta;
        uint32_t lost_link_delta;
    } wkc_attribution[16];
    /* 安全门的最后一次判定，供上层明确知道为何禁止输出 */
    uint32_t safety_blocking_reasons;
    bool safety_control_permitted;
    bool fault_latched;
    bool dc_required;
    bool dc_configured;
    bool dc_startup_stable;
    uint16_t dc_reference_slave;
    uint32_t process_data_phase_ns;
    uint32_t dc_startup_cycles_requested;
    uint32_t dc_startup_cycles_completed;
    uint64_t dc_startup_exchanges;
    int64_t dc_startup_phase_error_ns;
    int64_t last_dc_time_ns;
    bool safe_op_reached;
    bool op_reached;
    bool all_axes_enabled_reached;
    bool motion_started;
    bool motion_completed;
    /*
     * 回零这一轮走到哪里。configured 为假表示本部署没有回零轴，下面两项无意义。
     * completed 为真时会话按"全部轴报 bit12"自动停机（与运动方案走完同一条出口）；
     * failed 为真表示至少一轴报了 bit13 或超过时限，status 里是具体是哪一档。
     */
    bool homing_configured;
    size_t homing_axis_count;
    bool homing_completed;
    bool homing_failed;
    /*
     * 外部目标被合理性判据拒收的记录（判据见 emaster/motion/target_guard.h）。
     *
     * target_rejected_count 数的是**被拒的目标条数，不是拍数**。这一条区分要紧：
     * 外部目标缓冲区是覆盖式最新值（session_control 每拍都读同一个值），按拍计数
     * 会让一个卡住的坏目标在 1 kHz 下变成几百万次。计的是"连续处于被拒状态的段数"，
     * 所以客户端反复发同一个坏值只算一次。
     *
     * axis 与 offset 记的是**最后一次**被拒目标的现场（第几轴、偏了多少 counts）。
     * 两个字段只在 count > 0 时有意义。会话照常跑，它们不影响 status 之外的任何东西。
     */
    uint64_t target_rejected_count;
    size_t target_rejection_axis;
    uint64_t target_rejection_offset_counts;
    /*
     * 设点通道（只写套接字）这一轮发生了什么。通道没开时全是零、enabled 为假。
     *
     * 这些都是"发生了什么"的计数，不是"应该发生什么"的期望：主站不假设客户端频率，
     * 也就不报"应该收到多少条"。丢没丢包由 sequence_gaps 回答，客户端在收尾时是否还
     * 活着由 last_record_age_ns 回答，为什么被拒由 last_reject_reason 回答。
     *
     * last_sequence / last_client_time_ns 是客户端自己给的数，原样记下不做解释；
     * 主站判断超时用的是缓冲区的 last_update_ns（主站时钟），两者不要混看。
     */
    bool     setpoint_enabled;
    uint64_t setpoint_records_accepted;
    uint64_t setpoint_records_rejected;
    uint64_t setpoint_sequence_gaps;
    uint64_t setpoint_last_sequence;
    uint64_t setpoint_last_client_time_ns;
    /* 收尾时最后一条已采纳记录有多旧（纳秒）；整轮没收到过为 -1。 */
    int64_t  setpoint_last_record_age_ns;
    /* 取值见 emaster/setpoint/server.h 的 emaster_setpoint_reject_t。 */
    emaster_setpoint_reject_t setpoint_last_reject_reason;
    /* 最后一次被拒的轴号（0 起）。 */
    size_t   setpoint_last_reject_axis;
    /*
     * 全报告里这个布尔只有一个写点：安全门（session_supervisor.c）。命令口发起的
     * 停机也得走同一条路，否则报告会一边说"允许控制"（safety_control_permitted
     * 保持真）一边停机——那是最危险的一种错法。
     */
    bool stop_requested;
    emaster_stop_source_t stop_source;
    bool safe_output_sent;
    bool safe_state_reached;
    /*
     * P9.3: safe_state_reached 为假时，是失败在哪一步。为真时恒为 NONE。
     * communication_usable 为假时 stop_process_data 根本不会被调用，此时也是 NONE
     * ——那种情况的结论由 status/safe_output_sent 给出，不要从本字段读。
     */
    emaster_shutdown_stop_fault_t shutdown_stop_fault;
    /* 这一轮的停机循环按哪条判据判的。见 emaster_shutdown_stop_criterion_t。 */
    emaster_shutdown_stop_criterion_t shutdown_stop_criterion;
    /*
     * P8.3: 连续迟到动作的档位与结果。连续段本身记在每轴的 timing
     * （sync0_late_max_consecutive / max_sync0_late_run_exchange）里。
     *
     * 阈值为 0 表示只记账、不动作——本轮默认如此，因为连续段能到几拍还没实测过。
     * 这个字段写进报告是为了让每份报告自证走了哪条臂。
     */
    uint32_t dc_late_consecutive_threshold;
    bool dc_late_threshold_exceeded;
    size_t dc_late_threshold_axis;
    bool sync0_disabled;
    bool restore_init_succeeded;
    bool diagnostic_preop_reached;
    /*
     * 停机时"失能是否真的做到了"的四个计数。它们回答的是用户那句要求：
     * **系统说关，就得是真的关。**
     *
     * 为什么不能只看 safe_state_reached：那个布尔说的是**主站视角**（安全停机帧
     * 发出去了、状态字读到了"未使能"），而 PDO 只在 OP 下有效——掉出 OP 的轴收不到
     * 任何停用帧，却仍然是"安全停机完成"。2026-10-08 与 2026-10-12 两次实测都抓到
     * 这个形状：报告写安全停机完成，独立扫描读 0x6041 却是 0x1237（Operation enabled）。
     *
     * 所以停机时逐台走邮箱「读 6041 → 写 6040=0 → 再读 6041」，这四个数就是那次核对：
     *   attempted             —— 写调用发出去了几台
     *   statusword_bit2_clear —— 读回来 bit2=0 的有几台
     *   statusword_bit2_set   —— 读回来仍然 bit2=1 的有几台
     *   statusword_unreadable —— 读不回来的有几台
     * 不变式：statusword_bit2_clear + statusword_bit2_set + statusword_unreadable == 轴数。
     *
     * 名字说的是**读到了什么**，不是"失能成没成"。bit2 不是失能判据：实测真使能
     * （current_state=8）时读回也是 0x1250。所以这一项不能叫 verified——那样它就会
     * 和控制台那行"停用确认"并排出现两个互相矛盾的结论（报告里 11/11 已验证，而
     * 结论行写失败），读者只能挑一个信。真还使能的证据是 statusword_bit2_set 那一项。
     *
     * 这一段不设任何前置条件（原先与停机诊断共用一个门槛，而那个门槛只在"到过 OP
     * 且成功切回 PRE-OP"时成立——最需要禁用的轴恰好被它挡住）。
     */
    size_t shutdown_disable_attempted_count;
    size_t shutdown_statusword_bit2_clear_count;
    size_t shutdown_statusword_bit2_set_count;
    size_t shutdown_statusword_unreadable_count;
    /*
     * 停机序言里停止 SDO 观测线程（pthread_join）的耗时。该窗口内不发送任何过程
     * 数据，超过驱动器的同步容差即触发 AL 0x1A 掉出 OP（2026-09-14 台架证据）。
     * 记录成数值才能判断"序言阻塞"这个解释是否留有裕量。
     */
    uint64_t shutdown_observer_join_ns;
    /*
     * 停机序言里过程数据中断的总窗口：最后一条周期帧的发送结束时刻 → 第一条安全停机帧的
     * 发送结束时刻（同一 CLOCK_MONOTONIC 时基）。join 只是这个窗口里的一个分项，两次 AL
     * 快照、观测线程收尾与审计解封同样在其中，只量 join 会低估驱动器真正看到的缺口。
     * 0 表示未测到（没有成功的周期交换，或停机路径整个没走）。
     */
    uint64_t shutdown_prologue_gap_ns;
    /*
     * 周期尾部各段的耗时上限。host_receive_end_ns 在错误计数器读取之后才取，
     * 所以 timing 里的 round_trip 已经把邮箱推进与 3 次 FPRD(0x0300) 算进去了；
     * 只给合计值区分不出"收包慢""邮箱慢"和"FPRD 超时"，而三者的修法不同。
     */
    uint64_t tail_max_receive_ns;
    uint64_t tail_max_mailbox_ns;
    uint64_t tail_max_error_counter_ns;
    /*
     * 收包段上限，但只统计"真有帧回来"的周期（actual_wkc > 0）。
     *
     * tail_max_receive_ns 不能干这件事：超时周期的收包段时长恒等于超时值本身，
     * 是删失数据。拿它做帧超时的标定会让超时自我强化——超时越长，观测到的"上限"
     * 越长，于是超时更长。
     *
     * 与 frame_timeout_us 配对使用：后者由这个值导出，前者不进报告就没有依据可查。
     */
    uint64_t tail_max_receive_ok_ns;
    /*
     * 周期时序的越界分布与最长连续段。与上面的极值互补：极值回答"最坏有多坏"，
     * 这里回答"有多频繁、连不连续"——两者都要，缺一个就会把偶发当成恶化、
     * 或把持续轻微越界当成没问题。
     */
    emaster_timing_excursions_t timing_excursions;
    /*
     * 本周期实际使用的过程数据收包超时（µs）。固定为 cycle_ns/4，运行期不变
     * （EMASTER_FRAME_TIMEOUT_US 的对照实验支路除外）；报告里留最终值，让两次
     * 运行的超时差异可见而不是隐含。
     */
    uint32_t frame_timeout_us;
    /*
     * P8.2: 一个周期尾部最坏情况下会让周期线程阻塞多久（ns）。
     *
     * 尾部只有两处会阻塞：收包（最多 frame_timeout_us）与诊断读（轴数 × 每轴额度）。
     * 邮箱推进段不进这个账——它只对循环邮箱模式的从站做 I/O，而全仓没有一处把从站
     * 设成那个模式，所以它现在一次 I/O 都不做（实测 3.9 µs）。前提写在这里：将来
     * 若启用了循环邮箱模式，这一段必须并进这个数，否则本字段就不再是上界。
     *
     * 这个值由构造给出：每轴额度就是从"周期长度 − 收包超时"里除出来的，所以它
     * 恒 ≤ 一个周期。写进报告是让读者不必重算就能核对——最坏情况 ≤ 周期的证明在
     * 报告里，不在注释里。
     *
     * 唯一的例外是 EMASTER_FRAME_TIMEOUT_US 覆盖：那个开关按设计绕开一切钳位，
     * 故意允许把超时设到周期以上（判别实验要的就是这个）。所以报告里若看到这个
     * 值大于周期，先去看同段的 frame_timeout_us 是不是被覆盖过了，再怀疑代码。
     */
    uint64_t tail_blocking_budget_ns;
    /*
     * P8.2: 诊断读的每轴额度（µs），即 (周期 − 收包超时) ÷ 轴数，上限 250。
     *
     * 单独写出来是因为它才是"这一拍读不读得成"的那个数：0 表示额度不足下限、
     * 本拍整块跳过。从 tail_blocking_budget_ns 反推要再做一次除法，而"读不成"
     * 的判据不该要求读者做算术才能确认。
     */
    uint32_t error_counter_timeout_us;
    /* FPRD(0x0300) 返回 wkc<=0 的次数与首次交换号（每次读取各带算出来的每轴额度）。 */
    uint64_t error_counter_read_fail_count;
    uint64_t first_error_counter_read_fail_exchange;
    /*
     * 错误计数器是诊断，不是控制：改为每 N 个周期读一次，且本周期已经在承压
     * （WKC 不符或收包段超常）时整段跳过——那种周期读也读不到，只会再叠最多
     * 轴数 × 额度 的超时。这两个计数把"采样密度"和"因承压跳过"分开记账，否则
     * 报告里看不出计数器是每周期读的还是抽样的。
     */
    uint64_t error_counter_read_attempt_count;
    uint64_t error_counter_skip_count;
    uint64_t first_error_counter_skip_exchange;
    /*
     * P8.2: 第三类跳过——轴数太多，除出来每轴不够下限，本周期整段不读。
     *
     * 与上面那个"因承压跳过"分开记，理由同"跳过与读失败分开记"：两者的成因和
     * 处置完全不同。承压跳过是"这一刻读了也没用"，会随负载消失；本跳过是"这台
     * 机器永远读不了"，在轴数降到某个数之前每一拍都会记一次。混在一个计数里，
     * 报告上看到的只是"跳过了很多次"，看不出是哪一种。
     */
    uint64_t error_counter_skip_budget_count;
    uint64_t first_error_counter_skip_budget_exchange;
    /*
     * P9.2: SOEM 邮箱错误环的消费记录。环由 SOEM 自己维护，主站此前从未取用
     * （emaster_soem_pop_error_safe 全仓无调用者），等于放弃了总线侧唯一带时间戳
     * 的那条记录。现在周期里每拍取一次（空环时就是一次比较），停机收尾再取一次。
     *
     * soem_error_dropped_count 只数"取到了但本报告环已经放不下"，不数 SOEM 自己在
     * 环满时丢掉的（它在 ecx_pusherror 里静默覆盖最旧一条，不计数，我们也看不到）。
     */
    uint64_t soem_error_count;
    uint64_t soem_error_dropped_count;
    size_t soem_error_event_count;
    emaster_soem_error_event_t soem_errors[EMASTER_SOEM_ERROR_CAPACITY];
    /* 从定时点到周期尾部结束的总耗时超过一个周期的次数与首次交换号。 */
    uint64_t over_budget_cycle_count;
    uint64_t first_over_budget_exchange;
    /*
     * 相邻两次发帧之间的实际间隔（上一次 send_end → 本次 send_end，同一 CLOCK_MONOTONIC
     * 时基）。这是驱动器真正看到的过程数据节奏：over_budget_cycle_count 量的是主站自己
     * 一个周期里花了多久，而驱动器掉出 OP 判的是"两帧之间隔了多久"。恢复路径
     * （emaster_cycle_clock_recover）把 deadline 推到 next 边界时会整周期跳发，
     * 这时主站内部各段计时全都正常，只有这个间隔会露出来。
     *
     * 计数阈值取 1.5 个周期，不能取 1 个周期：DC 相位修正让正常间隔在 1 ms 上下抖动，
     * 按 1 个周期判会把约一半的正常周期算成缺口。max 无阈值，直接取运行期极值。
     */
    uint64_t frame_interval_max_ns;
    uint64_t frame_interval_max_exchange;
    uint64_t frame_interval_gap_count;
    uint64_t first_frame_interval_gap_exchange;
    /* 首次 WKC 不符 / 首次截止超时那两个周期各自的实际帧间隔（0 = 未测到）。 */
    uint64_t first_mismatch_frame_interval_ns;
    uint64_t deadline_miss_frame_interval_ns;
    /*
     * 周期尾部未被已有分段覆盖的那一段：从 receive_end（错误计数器读取之后）到周期末尾
     * 截止检查之前的耗时。中间是 timing 统计、现场入环和逐轴 PDO 审计输出，此前没有
     * 计时点，1 ms 超限里如果有大块时间落在这里，报告无法回答。
     */
    uint64_t tail_uncovered_max_ns;
    uint64_t tail_uncovered_max_exchange;
    uint64_t deadline_miss_tail_uncovered_ns;
    /* 首次 WKC 不符的整体坐标；逐轴现场在 axes[] 的 first_mismatch_* 里。 */
    bool first_mismatch_present;
    uint64_t first_mismatch_exchange;
    int first_mismatch_wkc;
    /*
     * 通信缺口（连续 WKC 不符或整帧未回）与恢复后的驱动器侧状态。
     *
     * 缺口期间主站收不到任何从站数据，"驱动器当时处于什么状态"在物理上无法观测；
     * 能记录的是缺口起止、缺了多少拍，以及**恢复后立刻读一次 AL 状态**——那一次
     * 读到的才是"驱动器在这段缺口里是否掉出 OP、错误码是什么"。不给这一段，
     * 报告只能证明主站丢过帧，证明不了驱动器经历过什么。
     */
    uint64_t comm_gap_last_start_exchange;
    uint64_t comm_gap_last_end_exchange;
    uint32_t comm_gap_last_frames;
    uint16_t comm_gap_recovered_al_state;
    bool comm_gap_recovered_al_valid;
    /*
     * 本轮运行记录文件。由独立记录器在启动时把路径写进
     * /tmp/emaster-<部署>-recording.path，主站发布报告时读一次。
     * 空串表示"没有记录器在跑"——报告照常发布，但事后没有逐帧数据可回放。
     */
    char recording_path[256];
    bool recording_present;
    /* 首次截止超时对应的周期号（0 = 未出现）。 */
    uint64_t first_deadline_missed_exchange;
    /*
     * P11.3: "进入 OP → 周期循环"这段交接的仪表。
     *
     * 交接原先整块排在 OP 请求循环之后：读各轴 ESC 看门狗寄存器（每轴两次 FPRD，
     * 超时用 EC_TIMEOUTRET=2000 µs）、建立 OP 起点、创建观测线程。这三件事期间一帧
     * 过程数据都不发，实测让周期线程连续占核 852 µs，越过一个周期边界被判成截止期
     * 错失，再由 recover 赔掉整整一帧（每次会话恰好一次，落点固定在交接拍）。
     *
     * 现在交接被切碎塞进 OP 请求循环：每轮照常交换一次（发帧），之后最多做一个
     * 总线上可见的动作。这几个数回答"每一片有多贵"——上界必须能从报告里查到，
     * 而不是靠推理。sliced 为真才说明走的是新路径（对照旧构建用）。
     */
    bool handover_sliced;
    /* 交接期间最后一拍的交换号（帧距若在其后立刻变成两个节拍点，就是这里没切干净）。 */
    uint64_t handover_last_exchange;
    /* 交接多用了几个 OP 请求周期。旧的整块做法这里是 0。 */
    uint64_t handover_exchanges;
    /* 单轴两次 FPRD 的最长耗时；0 表示一次都没读成。 */
    uint64_t handover_watchdog_read_max_ns;
    /* 建立 OP 起点（纯计算，不走总线）与创建观测线程的一次性耗时。 */
    uint64_t handover_position_prepare_ns;
    uint64_t handover_observer_start_ns;
    /* 上面三个里最大的那个：交接段单片的耗时上界。 */
    uint64_t handover_max_slice_ns;
    /*
     * P9.4: 命令服务器的流量记账。这三个数此前只以 stderr 的形式存在——每条命令
     * 两行，100 Hz 的目标流就是 200 行/秒（一次 180 s 的往返跑出 1.1 MB 日志）。
     * 于是"命令有没有在流"在报告里查不到，而这件事不该只有日志知道。
     *
     * 三个计数互斥且穷尽一条命令的三种去向：入队 / 认不出 / 队列满被丢。
     * 在停机销毁命令服务器时写入一次（线程 join 之后读，无竞态）。
     */
    uint64_t command_received_count;
    uint64_t command_invalid_count;
    uint64_t command_queue_full_count;
    emaster_observation_report_t observation;
    emaster_shutdown_prologue_t shutdown_prologue;
    emaster_shutdown_cycle_trace_t shutdown_cycles;
    emaster_observer_stop_trace_t observer_stop;
    size_t thread_schedstat_count;
    emaster_thread_schedstat_t thread_schedstat[EMASTER_THREAD_SCHEDSTAT_CAPACITY];
    emaster_cycle_trace_t cycle_trace;
    emaster_cycle_failure_t first_cycle_failure;
    emaster_runtime_failure_t first_runtime_failure;
    /*
     * 传感器段：身份、映像与 DC 的结果。
     *
     * 没有这一段时，传感器配错位置/长度只在 stderr 出现一次，报告里只剩一句
     * BUS_TOPOLOGY 泛化文案——而报告是事后唯一能翻的东西。
     */
    size_t sensor_count;
    /* 与拓扑容量一致（生成器 EMASTER_TOPOLOGY_SENSORS_CAPACITY = 16）。 */
    emaster_control_session_sensor_result_t sensors[EMASTER_CONTROL_SESSION_MAX_SENSORS];
    emaster_run_audit_t audit;
} emaster_control_session_report_t;

/*
 * 停止回调由应用层实现，必须无阻塞且可从周期线程直接调用。返回 true 后，会话发送安全
 * 输出并退出周期循环。传入 NULL 表示持续运行，直到总线或驱动状态发生错误。
 */
typedef bool (*emaster_control_session_stop_requested_t)(void *user_data);

/* 生命周期通知与命令来源无关，回调必须无阻塞且不得访问 SOEM */
typedef void (*emaster_control_session_state_changed_t)(
    emaster_control_state_t state,
    emaster_control_session_status_t status,
    void *user_data);

/* 周期反馈只在回调执行期间有效，调用者如需跨线程使用必须自行复制 */
typedef struct
{
    uint64_t cycle;
    emaster_control_state_t state;
    emaster_control_session_status_t status;
    bool fault_latched;
    bool control_permitted;
    uint32_t blocking_reasons;
    const emaster_control_session_axis_result_t *axes;
    size_t axis_count;
} emaster_control_feedback_frame_t;

typedef void (*emaster_control_session_feedback_updated_t)(
    const emaster_control_feedback_frame_t *feedback,
    void *user_data);

/*
 * 应用层位置目标来源回调。
 *
 * 执行环境：主站周期线程（实时上下文，1ms周期）
 *
 * 严格约束（违反将导致主站失效）：
 * - 执行时间：必须在 10 微秒内返回（推荐 < 5us）
 * - 无阻塞操作：禁止 I/O、互斥锁、条件变量、信号量
 * - 无动态分配：禁止 malloc/free/new/delete
 * - 无系统调用：禁止文件操作、网络操作、时间查询
 * - 不得访问 SOEM：axes 参数是只读快照，不得调用 EtherCAT API
 *
 * 参数：
 * - cycle: 周期计数器（从0开始）
 * - axes: 当前周期的轴状态快照（只读），包含实际位置、状态字等
 * - axis_count: 轴数量
 * - targets: 输出缓冲区（由回调填充），每轴一个 emaster_axis_target_t
 * - target_capacity: 输出缓冲区容量（当前总是等于 axis_count）
 * - user_data: 用户自定义数据指针
 *
 * 返回值：
 * - EMASTER_POSITION_TARGET_SOURCE_UPDATED: 已填充新目标到 targets
 * - EMASTER_POSITION_TARGET_SOURCE_HOLD: 本周期无新目标，保持当前位置
 * - 其他值: 视为错误，触发安全停机
 *
 * 错误传播：
 * - 回调返回错误 → 主站设置 MOTION_INVALID 状态 → 安全门阻止输出 → 主站停止
 * - 后验证失败（限位、速率） → 同上
 * - 硬件写入失败 → 同上
 *
 * 线程安全：
 * - 回调在主站周期线程中执行（与会话状态同线程）
 * - user_data 必须对回调线程可见且线程安全
 * - 如需与其他线程通信，使用无锁数据结构或原子操作
 *
 * 示例用法：
 *
 *   // 静态缓冲区（避免动态分配）
 *   static emaster_axis_target_t external_targets[MAX_AXES];
 *   static _Atomic bool targets_ready = false;
 *
 *   emaster_position_target_source_result_t my_callback(
 *       uint64_t cycle,
 *       const emaster_control_session_axis_result_t *axes,
 *       size_t axis_count,
 *       emaster_axis_target_t *targets,
 *       size_t target_capacity,
 *       void *user_data)
 *   {
 *       if (!atomic_load(&targets_ready)) {
 *           return EMASTER_POSITION_TARGET_SOURCE_HOLD;
 *       }
 *
 *       for (size_t i = 0; i < axis_count; i++) {
 *           targets[i] = external_targets[i];
 *       }
 *
 *       return EMASTER_POSITION_TARGET_SOURCE_UPDATED;
 *   }
 *
 * targets 只有在返回 UPDATED 时才会被采用。每轴的 value 是主量，按该轴声明的 quantity
 * 解释（位置/速度/力矩计数）；torque 与 MIT 的 velocity/kp/kd 各自带 present 标记，
 * 标记为假表示这一拍没给，主站不写对应的 PDO 字段。
 */
/*
 * 每轴一帧的目标量。
 *
 * value 是"主量"：按该轴模式声明的 quantity 解释（位置/速度/力矩计数），主站把它
 * 写进对应的那个字段。torque 是 0x6071（力矩偏移/前馈），只在模式显式声明
 * target_torque 且 PDO 映射里有这一项时才写——用于 CSP 部署下"同帧写位置与力矩"。
 *
 * 两者同一帧写给同一个 RxPDO；声明里没有的量一律不写。
 */
typedef struct
{
    int32_t value;
    int32_t torque;
    bool torque_present;
    /* MIT 的三个附加量：速度前馈、Kp、Kd。present 为假表示"这一拍没给"。 */
    int32_t velocity;
    int32_t kp;
    int32_t kd;
    bool velocity_present;
    bool kp_present;
    bool kd_present;
} emaster_axis_target_t;

typedef emaster_position_target_source_result_t (*emaster_control_session_position_target_source_t)(
    uint64_t cycle,
    const emaster_control_session_axis_result_t *axes,
    size_t axis_count,
    emaster_axis_target_t *targets,
    size_t target_capacity,
    void *user_data);

/*
 * 外部位置目标缓冲区：由上层（工具或应用）分配和初始化，
 * 通过 callbacks 注入会话；总线层只持有指针，不拥有内存。
 * 使用方负责互斥锁的 PTHREAD_MUTEX_INITIALIZER 初始化。
 *
 * 类型定义搬到了 emaster/motion/external_target_buffer.h（本头文件包含它，用的人
 * 不用改 include）。搬的理由是设点通道要写这份结构，而它不该为此去拉总线层这一
 * 大串头文件。字段与语义没有变，见那个文件顶部的说明。
 */

/* 应用层回调集中管理，不改变主会话函数签名。 */
typedef struct
{
    emaster_control_session_stop_requested_t stop_requested;
    void *stop_user_data;
    emaster_control_session_state_changed_t state_changed;
    void *state_user_data;
    emaster_control_session_feedback_updated_t feedback_updated;
    void *feedback_user_data;
    emaster_control_session_position_target_source_t position_target_source;
    void *position_target_source_user_data;
    /*
     * 回调路径上没有可调的限幅旋钮，这是有意的。
     *
     * 这里原先有两个（统一跟随误差上限、统一单步上限）。两者都已删除：单步上限比的是
     * 相邻两条目标的差，于是同一个配置下允许的速度随客户端发送频率线性变化——那是
     * 客户端该定的数，不是主站该定的数；跟随误差上限在这条路径上从来没被赋过值，
     * 是一道永远不跳的闸（逐轴阈值只由运动方案路径写入）。
     *
     * 保留下来的只有一条：目标离**实际位置**太远就拒收（target_guard.h）。它不看
     * 增量，所以与客户端频率无关；上限逐轴取自本轴的运行时 position_scale，所以
     * 不需要、也不接受调用方再传一个数进来。要改它，改部署键。
     */
    /*
     * 外部目标双缓冲区：由调用方分配并用 PTHREAD_MUTEX_INITIALIZER 初始化，
     * 生命期须覆盖整个会话；NULL 表示本次会话不使用外部目标通道。
     */
    emaster_external_target_buffer_t *external_target_buffer;
} emaster_control_session_callbacks_t;

/*
 * 按部署计划建立 EtherCAT 过程数据会话。SAFE-OP 首帧会先从 6064 初始化 607A，防止 CSP
 * 使能时追逐零位置；进入 OP 后，每周期根据 6041 计算并发送 6040。部署未引用运动方案时持续
 * 保持启动位置；引用已批准方案时由独立轨迹模块生成全轴目标，完成后自动执行安全停止。
 * position_target_source 回调存在时，OP 中的 CSP 目标改由该回调按周期提供，固定轨迹不再推进。
 * 任意失败和正常停止路径都会尝试安全停用、关闭 Sync0 并请求恢复 INIT，结果分别记录。
 */
emaster_control_session_status_t emaster_soem_control_session(
    const emaster_session_plan_t *plan,
    emaster_control_session_axis_result_t *axis_storage,
    size_t axis_capacity,
    const emaster_control_session_callbacks_t *callbacks,
    emaster_control_session_report_t *report);

/* 调用者完成报告输出后必须释放会话内部自动采集的审计记录。 */
void emaster_control_session_report_destroy(emaster_control_session_report_t *report);

#endif
