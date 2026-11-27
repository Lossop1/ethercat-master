#ifndef EMASTER_CONFIG_RUNTIME_CONFIG_H
#define EMASTER_CONFIG_RUNTIME_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum
{
    EMASTER_SYNC_STRATEGY_SM = 0,
    EMASTER_SYNC_STRATEGY_DC = 1
} emaster_sync_strategy_t;

/* 审批状态是运行资格，不使用自由文本在业务代码中判断。 */
typedef enum
{
    EMASTER_OPERATION_PROFILE_DRAFT = 0,
    EMASTER_OPERATION_PROFILE_APPROVED = 1
} emaster_operation_profile_approval_t;

typedef enum
{
    EMASTER_CONFIG_SDO_VALUE_U8 = 0,
    EMASTER_CONFIG_SDO_VALUE_I8,
    EMASTER_CONFIG_SDO_VALUE_U16,
    EMASTER_CONFIG_SDO_VALUE_I16,
    EMASTER_CONFIG_SDO_VALUE_U32,
    EMASTER_CONFIG_SDO_VALUE_I32
} emaster_config_sdo_value_type_t;

typedef enum
{
    EMASTER_MODE_DISPLAY_REQUIRED = 0,
    EMASTER_MODE_DISPLAY_DIAGNOSTIC = 1
} emaster_mode_display_policy_t;

/*
 * 一个模式的目标量。外部目标通道收的是一个**数**，而这个数是什么量、量纲如何，
 * 由模式决定，不是主站猜的：同一条通道在位置模式下是位置计数、在速度模式下是
 * 计数每秒、在力矩模式下是千分比。判据与断供行为随之完全不同：
 *
 *   NONE      该模式没有周期目标（回零：参考点搜寻由驱动器自己走）。反馈仍是
 *             实际位置——那是参考点搜寻的结果。
 *   POSITION  目标与反馈都是位置。目标离实际位置太远要拒收；断供保持在原位。
 *   VELOCITY  目标与反馈都是速度。**不判距离**（速度减位置没有意义，判了就是
 *             每条都拒）；断供写 0——保持上一条速度等于轴一直跑。
 *   TORQUE    目标与反馈都是力矩。同样不判距离；断供写 0——保持上一条力矩等于
 *             轴一直出力。
 *
 * 为什么声明而不是按模式号推断：模式号在不同厂商的说明书里指的不是同一件事
 * （同一取值在一家是 PVT、在另一家可能是别的），而"这个数是位置还是速度"必须
 * 与设备档声明的模式集合、与运行方案选的模式一起说清楚才成立。
 */
typedef enum
{
    EMASTER_MODE_QUANTITY_NONE = 0,
    EMASTER_MODE_QUANTITY_POSITION,
    EMASTER_MODE_QUANTITY_VELOCITY,
    EMASTER_MODE_QUANTITY_TORQUE
} emaster_mode_quantity_t;

typedef enum
{
    EMASTER_MOTION_PROFILE_DRAFT = 0,
    EMASTER_MOTION_PROFILE_APPROVED = 1
} emaster_motion_profile_approval_t;

typedef enum
{
    EMASTER_MOTION_COORDINATE_MOTOR_ROTOR = 0,
    EMASTER_MOTION_COORDINATE_OUTPUT_SHAFT = 1
} emaster_motion_coordinate_t;

typedef enum
{
    EMASTER_MOTION_TRAJECTORY_RELATIVE_LINEAR_POSITION = 0,
    EMASTER_MOTION_TRAJECTORY_CONSTANT_VELOCITY
} emaster_motion_trajectory_t;

/* P2.5: 故障隔离策略 */
typedef enum
{
    EMASTER_FAULT_POLICY_GLOBAL_STOP = 0,     /* 任一轴故障 → 全部停止（默认，最安全） */
    EMASTER_FAULT_POLICY_AXIS_ISOLATION = 1   /* 单轴隔离，其他轴继续运行（实验性） */
} emaster_fault_policy_t;

typedef struct
{
    uint16_t index;
    uint8_t subindex;
    emaster_config_sdo_value_type_t type;
    /* 统一保存配置整数；具体字节宽度和符号由 type 决定。 */
    int64_t value;
} emaster_sdo_write_config_t;

typedef struct
{
    const char *name;
    uint16_t index;
    uint8_t subindex;
    emaster_config_sdo_value_type_t type;
} emaster_sdo_read_config_t;

/* 一个运行方案声明可选的 CiA 402 模式及其需要的收发 PDO 字段。 */
typedef struct
{
    const char *mode_id;
    int8_t value;
    /* 目标通道收的那个数是什么量；外部目标通道的判据与断供行为都按它分。 */
    emaster_mode_quantity_t quantity;
    const char *const *required_rx_fields;
    size_t required_rx_field_count;
    const char *const *required_tx_fields;
    size_t required_tx_field_count;
    /* 模式显示异常是否阻断控制由运行方案声明，诊断模式仍会持续采集并报告 6061。 */
    emaster_mode_display_policy_t mode_display_policy;
    /* 设备模式除标准 6060 外需要的供应商 SDO，由运行配置显式声明。 */
    const emaster_sdo_write_config_t *safeop_to_op_sdo_writes;
    size_t safeop_to_op_sdo_write_count;
    /* 诊断对象由模式配置声明；通用总线层只按类型读取，不解释供应商语义。 */
    const emaster_sdo_read_config_t *final_sdo_reads;
    size_t final_sdo_read_count;
    /*
     * 本模式从"主站发出启动"到"驱动器报完成"最多允许多久，毫秒。
     *
     * 只对 quantity == NONE（回零）有定义：那一步由驱动器自己走，主站只能等它的
     * 状态位；没有上限，一台找不到参考点的驱动器会让会话一直使能着等下去。其它
     * 模式写 0 —— 它们的节拍由上层目标决定，主站不设总时限。
     *
     * 0 表示未配置。回零模式在配置层必须给正数（生成器与校验器都这么挡），
     * 运行期把 0 当作"不设时限"并如实写进报告。
     */
    uint32_t completion_timeout_ms;
} emaster_operation_mode_t;

/* 运行方案是设备事实之上的可选择配置，不把任何数值写死在通用代码中。 */
typedef struct
{
    const char *profile_id;
    emaster_operation_profile_approval_t approval;
    const char *device_profile_id;
    const char *pdo_set_id;
    emaster_sync_strategy_t sync_strategy;
    bool has_assign_activate;
    uint32_t assign_activate;
    bool has_cycle_ns;
    uint32_t cycle_ns;
    /* 主站过程帧在 DC 周期内的目标相位，由运行方案显式给出。 */
    bool has_process_data_phase_ns;
    uint32_t process_data_phase_ns;
    /* 请求 OP 前在 SAFE-OP 连续交换过程数据的周期数。 */
    bool has_dc_startup_cycles;
    uint32_t dc_startup_cycles;
    bool has_sync0_shift_ns;
    int32_t sync0_shift_ns;
    bool has_sm2_sync_type;
    uint16_t sm2_sync_type;
    bool has_sm3_sync_type;
    uint16_t sm3_sync_type;
    /* 草案可以不选择模式；已批准方案必须指向下方 modes 中的一项。 */
    const char *selected_mode_id;
    const emaster_operation_mode_t *modes;
    size_t mode_count;
} emaster_operation_profile_t;

/* 每轴只保存工程单位下的命令和边界；运行时必须使用该轴真机换算参数生成 PDO 原始值。 */
typedef struct
{
    const char *axis_id;
    /* CSP 使用相对位置；CSV 使用目标速度。未使用的字段必须由配置校验器拒绝或明确为零。 */
    int32_t relative_angle_millidegrees;
    int32_t target_velocity_millidegrees_per_second;
    uint32_t acceleration_millidegrees_per_second2;
    uint32_t deceleration_millidegrees_per_second2;
    uint32_t max_following_error_millidegrees;
    uint32_t max_velocity_error_millidegrees_per_second;
    /* 执行前必须与当前物理从站的 608F/6091 读回完全一致。 */
    uint32_t expected_encoder_increments;
    uint32_t expected_encoder_motor_revolutions;
    uint32_t expected_gear_motor_revolutions;
    uint32_t expected_gear_shaft_revolutions;
} emaster_motion_axis_config_t;

/* 一份运动方案描述一次全轴原子发布的轨迹，不能只覆盖部署中的部分轴。 */
typedef struct
{
    const char *motion_profile_id;
    emaster_motion_profile_approval_t approval;
    const char *required_mode_id;
    emaster_motion_trajectory_t trajectory;
    emaster_motion_coordinate_t coordinate;
    uint32_t duration_ms;
    uint32_t settle_ms;
    const emaster_motion_axis_config_t *axes;
    size_t axis_count;
} emaster_motion_profile_t;

/*
 * 拓扑条目只保存用户在拓扑配置中确认的静态关系。position 是总线顺序，
 * profile_id 用于在设备目录中选择身份和 PDO 事实；本模块不解释过程数据。
 */
typedef struct
{
    uint16_t position;
    const char *axis_id;
    const char *profile_id;
    /*
     * ESC 序列号（0x1018:04）。0 表示这份拓扑没有登记序列号，运行期退回
     * "身份三元组 + 环序"的老做法。非 0 时它就是轴到物理从站的键：同型号
     * 从站换了环序，主站按序列号找，不按谁先出现。
     */
    uint32_t serial_number;
} emaster_topology_slave_config_t;

/*
 * 传感器条目：只声明"环上有这么一个只读从站"。
 *
 * 单独一段而不是塞进 slaves，是因为 slaves 的语义是轴：运行期按它建轴、使能、
 * 下发目标、做停机判据。传感器没有状态机、没有目标，塞进去会让整条轴路径都要
 * 判断"这个轴其实不是轴"。分成两段后，轴路径一行都不用改。
 *
 * 传感器仍然进 WKC 与 DC 域：它掉线按轴故障处理（WKC 不符即停机）。
 */
typedef struct
{
    uint16_t position;
    const char *sensor_id;
    const char *profile_id;
    uint32_t serial_number;
} emaster_topology_sensor_config_t;

/* status 原样保存用户给出的配置事实，基础设施不自行解释审批语义。 */
typedef struct
{
    const char *topology_id;
    const char *status;
    const emaster_topology_slave_config_t *slaves;
    size_t slave_count;
    /* 可缺省：旧配置没有 sensors 段时为空，行为与从前一致。 */
    const emaster_topology_sensor_config_t *sensors;
    size_t sensor_count;
} emaster_topology_config_t;

/* 部署配置把主机、专用 EtherCAT 网口和逻辑拓扑绑定在一起。 */
typedef struct
{
    const char *deployment_id;
    const char *hostname;
    const char *ethercat_interface;
    const char *management_interface;
    const emaster_topology_config_t *topology;
    const emaster_operation_profile_t *const *operation_profiles;
    size_t operation_profile_count;
    const emaster_motion_profile_t *motion_profile;
    /* 运行报告路径由部署决定，主站每次原子覆盖该文件，不在命令行追加参数。 */
    const char *run_report_path;
    /*
     * 报告历史副本的保留份数。0 表示不留历史（只保留 run_report_path 那一份）。
     *
     * run_report_path 是覆盖写，同一部署跑一百次只会剩最后一个文件，而"上一轮跑成
     * 什么样"往往正是要对比的东西——只靠 bench 脚本手工 cp 的话，换个人启动、或
     * 直接从命令行跑，历史就断了。份数在部署配置里给，因为"这个台架留多少轮证据"
     * 是部署的事实，不是程序常量。
     */
    uint32_t report_archive_keep;
    /* 错误恢复策略 ID，引用独立的策略配置；NULL 时使用 "default"。 */
    const char *error_recovery_policy_id;
    /* P2.5: 故障隔离策略，默认为 GLOBAL_STOP（向后兼容） */
    emaster_fault_policy_t fault_policy;
    /*
     * 实时调度参数属于主机，不属于设备：同样一台驱动器接到别的机器上，核编号和
     * 优先级都要重挑。此前它们写死在 apps/master/main.c 里（绑 11 核、优先级 80），
     * 换一台机器要么绑到不存在的核上直接启动失败，要么无声地绑错核。
     *
     * has_* 为假表示"这一维度不设置"，而不是"设成 0"：0 号核是合法的绑定目标，
     * 优先级 0 也是合法的 SCHED_FIFO 优先级，用 0 兼作"未配置"会把两者混为一谈。
     */
    bool has_realtime_priority;
    int32_t realtime_priority;
    bool has_realtime_cpu_core;
    int32_t realtime_cpu_core;
    /*
     * true：上面任何一项未能生效即拒绝启动。计时类实验必须用它——"以为绑上了其实
     * 没绑"会让整轮数据失去意义，而这种失败在报告里只体现为抖动变大。
     * false：失败如实写进报告并继续运行，未绑定的进程仍然能跑，只是不保证时序。
     */
    bool realtime_required;
    /*
     * 外部目标失活超时（毫秒）：外部控制器超过此时间未更新目标就退化为保持。
     * 0 表示使用内置默认值（200 ms）。
     */
    uint32_t external_target_timeout_ms;
    /* 纯传感器会话的周期来源（无轴时没有运行方案可借）。有轴时为 0，以运行方案为准。 */
    uint32_t cycle_ns;
    /*
     * 外部目标的偏移上限（负载侧毫度）：|目标 - 当前实际位置| 超过它就把这一条
     * 目标丢掉。0 表示使用内置默认值（90°）。
     *
     * 这不是限幅，也不是速度限制。主站不裁剪客户端给的值，也不替它规划；它只拦
     * "明显不合理"——符号翻转、未初始化值、量纲错位。判据是**距离**而不是增量，
     * 所以与客户端发送频率无关；上限按每轴自己的 608F/6091 读回值折算，所以 25:1
     * 与 28:1 的轴各有各的线。
     *
     * 触发的后果是拒收这一条，不是中止会话：其余轴照常跑，计数与现场进报告。
     * 这里原先还有一个 external_target_torque_limit_per_mille（CST 的力矩上限），
     * 已删——力矩上限和位置限幅一样属于"这个值合不合理"，那是客户端与驱动器的活。
     */
    uint32_t external_target_max_offset_millidegrees;
} emaster_deployment_config_t;

/* 以下接口只返回生成目录中的只读对象，调用者不得释放或修改返回值。 */
size_t emaster_topology_config_count(void);
const emaster_topology_config_t *emaster_topology_config_at(size_t index);
const emaster_topology_config_t *emaster_topology_config_by_id(const char *topology_id);

size_t emaster_deployment_config_count(void);
const emaster_deployment_config_t *emaster_deployment_config_at(size_t index);
const emaster_deployment_config_t *emaster_deployment_config_by_id(const char *deployment_id);

size_t emaster_operation_profile_count(void);
const emaster_operation_profile_t *emaster_operation_profile_at(size_t index);
const emaster_operation_profile_t *emaster_operation_profile_by_id(const char *profile_id);
const emaster_operation_profile_t *emaster_deployment_operation_profile_by_id(
    const emaster_deployment_config_t *deployment, const char *profile_id);

size_t emaster_motion_profile_count(void);
const emaster_motion_profile_t *emaster_motion_profile_at(size_t index);
const emaster_motion_profile_t *emaster_motion_profile_by_id(const char *profile_id);

#endif
