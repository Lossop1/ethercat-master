#ifndef EMASTER_BUS_SOEM_SESSION_INTERNAL_H
#define EMASTER_BUS_SOEM_SESSION_INTERNAL_H

#include <stdatomic.h>

#include "cia402/process_image.h"
#include "cyclic/clock.h"
#include "emaster/bus/command_server.h"
#include "emaster/bus/control_session.h"
#include "emaster/config/error_recovery_config.h"
#include "emaster/cyclic/window.h"
#include "emaster/multiaxis/coordinator.h"
#include "emaster/motion/velocity_profile.h"
#include "emaster/observation/ring.h"
#include "emaster/observation/server.h"
#include "emaster/observation/slow.h"
#include "emaster/observation/wire.h"
#include "emaster/safety/gate.h"
#include "session_observer.h"

/*
 * 单次会话拥有全部总线资源和周期存储。入口负责分配和释放，配置、交换、控制、
 * 退出各阶段只借用这里的资源；这些内部类型不得传入 CiA 402 或轨迹模块。
 *
 * SOEM 访问不是"只由会话线程执行"的——P4.3 的观测线程（session_observer_thread.c
 * 的 ecx_SDOread）与周期线程共用同一个 context 和 socket。之所以成立，靠的是
 * SOEM 的 Linux 移植自带的串行化，不是本项目的约定：
 *
 *   - 三把互斥锁 getindex_mutex / tx_mutex / rx_mutex 在 external/SOEM/oshw/linux/
 *     nicdrv.c:128-132 用 PTHREAD_PRIO_INHERIT 初始化，每次收发各取放一次
 *     （取 :223/:312/:404，放 :247/:326/:458）。持有时间是一次系统调用，有界；
 *     周期线程可能短暂等在这里，这是实时路径上的一处有界等待。
 *   - 收包是非阻塞的（nicdrv.c:420），且按帧内索引分流：收到不是自己要的帧时，
 *     存进对应索引的缓冲区并置 EC_BUF_RCVD（nicdrv.c:436-447），不是丢掉。所以
 *     观测线程**不会**把过程数据帧取走。
 *
 * 线程归属（与 tests/checks/soem_call_sites.sh 的 ALLOWED 一一对应，那张名单
 * 是这条约束的可执行检查，改动本段时必须同步）：
 *
 *   周期线程（RT）      session_exchange.c
 *   观测线程（P4.3）    session_observer_thread.c
 *   会话线程（周期外）  session_setup.c / session_start.c / session_shutdown.c
 *                       dc_prepare.c / preop_probe.c / session_observer.c
 *   多线程共用          soem_common.c（薄封装，线程由调用方决定）
 *
 *   独立进程（不属于任何会话）：apps/diagnose_slave/main.c 与
 *   apps/disable_drives/main.c。它们各自 ecx_init 一份自己的 context，用完
 *   ecx_close 退出，进程存活期间不与周期线程共存——所以既不共用 context 也不
 *   共用套接字，本段要串行化的那个竞争在这里根本不存在。
 *   之所以仍要登记：这条约束的可执行检查查的是**名单**（多一个调用点就要过一遍
 *   人眼），而"这个文件安全"的理由是进程隔离，不是锁。
 *
 * 另注：周期里的 ecx_mbxhandler 调用目前是空转——只有 ecx_slavembxcyclic() 把
 * 从站设成循环邮箱模式后它才真的收发，而全仓没有一处调用它。观察线程的邮箱
 * 往返走的是 SOEM 的直接阻塞路径，在它自己的线程里完成。
 */
typedef struct {
    const emaster_session_plan_t *plan;
    emaster_control_session_axis_result_t *axes;
    /*
     * 传感器与轴并存：传感器只读、不使能、不下发目标，所以单独一份结果，
     * 不塞进 axes。它与轴共用 WKC 与 DC 域——掉线按轴故障处理（已定口径）。
     */
    emaster_control_session_sensor_result_t *sensors;
    /*
     * 最近一次发布的传感器样本。观测线程只读它，周期线程每拍覆盖写：
     * 样本是纯快照，读到"上一拍的值"不影响正确性（时标随之一起读）。
     */
    emaster_observation_wire_sensor_sample_t sensor_sample;
    /* 样本的版本号：写前后各加一（奇数表示正在写），读者据此避撕裂。 */
    uint32_t sensor_sample_seq;
    emaster_control_session_report_t *report;
    ecx_contextt context;
    pthread_mutex_t error_ring_mutex;
    emaster_cia_process_image_t *images;
    emaster_cia402_controller_t *controllers;
    emaster_cia402_output_t *controller_outputs;
    uint16_t *status_words;
    int32_t *actual_positions;
    int32_t *target_positions;
    emaster_position_scale_t *motion_scales;
    const emaster_motion_axis_config_t **motion_axis_configs;
    emaster_relative_motion_axis_t *motion_axes;
    emaster_relative_motion_t motion;
    emaster_velocity_axis_t *velocity_axes;
    emaster_velocity_motion_t velocity_motion;
    bool velocity_motion_prepared;
    emaster_multiaxis_coordinator_t coordinator;
    /* 协调器的最后一次判定（emaster_multiaxis_status_t）。故障锁存时记入报告现场：
     * 非零说明是协调器拒绝了整帧，为零说明故障出在其后的健康检查或使能确认。
     * -1 表示协调器还没被调用过（配置或使能前就失败了），不是"通过"。 */
    int last_coordinator_status;
    /*
     * 环上实扫到的从站数（ecx_config_init 的返回）。-1 = 还没扫（配置在扫描之前就失败），
     * 0 = 扫了但环上无从站。
     *
     * 它进故障现场是因为一句话分不开两件事：环上少两台，与尾两席的身份对不上，在主站
     * 的输出里都只是 TOPOLOGY_MISMATCH 那一句。2026-10-14 台架实测，环上只有 10 台而
     * 配置写 12 台，报告里只有轴数=12，读者无法断定是"少站"还是"抽查到别的型号"。
     */
    int32_t bus_slave_count;
    emaster_cycle_clock_t clock;
    uint8_t *io_map;
    uint64_t exchange;
    /* 停机序言缺口的起点：最后一条周期帧的发送结束时刻（CLOCK_MONOTONIC ns）。
     * 在停机入口抓取，第一条安全停机帧发出后与终点相减，得到驱动器实际经历的数据中断窗口。 */
    uint64_t shutdown_prologue_start_ns;
    uint64_t transition_cycles;
    uint64_t op_transition_cycles;
    bool context_open;
    bool process_map_ready;
    bool sync0_started;
    bool cycle_output_active;
    bool dc_required;
    bool fault_latched;
    bool motion_prepared;
    emaster_control_session_stop_requested_t stop_requested;
    void *stop_user_data;
    /*
     * P12.1: 命令口（套接字 stop/shutdown）发起的停机请求。
     *
     * 名字与上面那个只差一个词，但两者**不是一回事**：上面是调用者装的函数指针
     * （SIGINT 那条路），这里是本会话自己的粘性标志。安全门要读的是"这两条路的
     * 或"，所以只允许通过 emaster_soem_session_stop_requested() 读——直接读其中
     * 一个，就等于又把它拆回两条路，那正是 P12.1 的病灶。
     */
    bool stop_requested_by_command;
    emaster_control_session_state_changed_t state_changed;
    void *state_user_data;
    emaster_control_session_feedback_updated_t feedback_updated;
    void *feedback_user_data;
    emaster_control_session_position_target_source_t position_target_source;
    void *position_target_source_user_data;
    int32_t *position_target_source_targets;
    /*
     * 逐轴的外部目标偏移上限（counts），由各轴的运行时 position_scale 折算而来，
     * 长度与轴数相同。0 表示该轴不判（换算不可用）。判据本身在
     * include/emaster/motion/target_guard.h，这里是它唯一的输入。
     */
    uint64_t *external_target_limits_counts;
    /*
     * report->target_rejected_count 数的是"被拒的段"而不是拍。外部目标缓冲区是
     * 覆盖式最新值，主站每拍都读到同一条目标；没有这个跨周期标志，一个卡住的坏目标
     * 会在 1 kHz 下被记成几百万次。
     */
    bool target_rejection_active;
    /* 错误恢复策略配置：从部署配置加载，与业务逻辑解耦 */
    const emaster_error_recovery_policy_t *error_recovery_policy;
    /* WKC 错误恢复计数器。连续段用联合计数，累计量改由下面两个滑动窗口承担。 */
    uint64_t wkc_consecutive_errors;
    /*
     * WKC 归因用的基线：OP 刚到达时各从站自己的错误计数。短帧发生时再读一次，
     * 相减即可指出"谁的计数器跳了"。基线只在第一次进 OP 时采，之后不变。
     */
    /*
     * 归因不能在做过程数据的实时线程里读寄存器：观测线程同时在用同一个 SOEM
     * 上下文做 SDO 读，两处并发会撞车（2026-11-30 实测段错误）。实时线程只置
     * 待处理标志，真正的读由观测线程完成。
     */
    bool wkc_attribution_enabled;
    /*
     * 收包打点：每拍记 (交换号, 收包耗时, WKC)，环形覆盖最近 64 拍。
     * 出现短帧/整帧缺失时置 dump 标志，由观测线程把这一圈打出来——打点本身
     * 不能写 I/O（在实时线程里）。
     */
    struct {
        uint64_t exchange;
        uint32_t receive_us;
        int32_t wkc;
    } wkc_trace[64];
    uint8_t wkc_trace_head;
    volatile bool wkc_trace_dump;
    /* 基线采样请求：交接窗口里不能做寄存器读（实测会丢整帧），交给观测线程首轮。 */
    volatile bool wkc_baseline_pending;
    volatile bool wkc_attribution_pending;
    uint64_t wkc_attribution_pending_exchange;
    bool wkc_baseline_valid;
    uint32_t wkc_baseline_invalid[16];
    uint32_t wkc_baseline_lost_link[16];
    uint16_t wkc_baseline_al_code[16];
    /*
     * 整帧缺失（actual_wkc <= 0）单独一套计数：它与"帧回来了但短"成因不同
     * （链路/调度 vs 从站不在 OP），阈值也各自配置，混用会让两类故障互相掩盖。
     */
    uint64_t no_frame_consecutive_errors;
    /*
     * 通信缺口跟踪：只用于记录，不参与任何判据。缺口期间收不到从站数据，所以这里
     * 记的是缺口自身的坐标；驱动器侧状态在缺口结束时读一次 AL 再落进报告。
     */
    bool comm_gap_open;
    uint64_t comm_gap_start_exchange;
    uint32_t comm_gap_frames;
    /*
     * 故障注入（仅测试用）：EMASTER_FAULT_DROP_AT=<交换号> 把那一拍伪装成"整帧未回"。
     * 0 = 不注入。存在的理由：断链路的实验最短也会断十几拍、必然越过容错阈值，
     * 于是"缺口恢复后读 AL"这段代码永远走不到；确定性丢一拍才能在真机上验证它。
     * 只在会话启动时读一次，健康路径上只多一次比较。
     */
    uint64_t fault_drop_at_exchange;
    /*
     * 累计阈值的滑动窗口计数，短帧与整帧缺失各一个。放在这里而不是本地静态变量：
     * 阈值判定分布在每次交换里，窗口必须跨周期存在，且必须随会话重建而清零。
     * 只有真出现错误时才被写入，因此健康周期上这两个结构一分钱不花。
     */
    emaster_cyclic_window_t wkc_window;
    emaster_cyclic_window_t no_frame_window;
    /*
     * 帧距仪表：上一次发帧结束时刻，以及它与本次之间的间隔。
     * 间隔在发帧后立刻算出，现场入环时直接取用，避免跨周期取值的错位。
     */
    uint64_t last_send_end_ns;
    bool last_send_end_valid;
    uint64_t frame_interval_ns;
    /* 实时命令服务器：运行期间接收外部命令（可选） */
    emaster_command_server_t *command_server;
    /* 外部目标双缓冲区：由上层注入，会话不拥有内存。 */
    emaster_external_target_buffer_t *external_target_buffer;
    /* P4.3: SDO 慢速观测线程 */
    pthread_t observer_thread;
    bool observer_thread_created;
    /* 跨线程停止标志：观测线程每次邮箱读之前都查它，停机序言的 join 延迟因此有界。
     * 用 volatile 而不是普通 bool，避免这个检查被优化掉后 join 又等满一次完整迭代。 */
    volatile bool observer_running;
    /*
     * 首次 WKC 不符时，周期线程只发一次**有界**广播读，不走 ecx_readstate 那条
     * "读不齐就退化成每从站一次、每次 2 ms"的路。读齐且状态一致就把逐轴字段当场
     * 填上；否则置这个标志，由观测线程补一次完整读。
     *
     * 为什么不能直接调 ecx_readstate：2026-10-12 的 A/B 实测（各 6 轮、只差这一件事）
     * 证明那次调用把一次 1 ms 的丢帧放大成 3.000 ms 的帧间隔——A 组 6 轮掉 2 轮轴，
     * B 组 6 轮一次不掉，而 B 组同样发生了丢帧（mismatch=2）。放大器就是那次读。
     *
     * 也不能整个挪给观测线程：session_exchange.c 那段注释记着"真正有判别力的是
     * 前一份现场"，晚 50 ms 读到的已经是掉出之后的状态，因果就分不出来了。
     */
    volatile bool first_mismatch_detail_wanted;
    /*
     * 首次不符补读的有界放宽窗口（单调纳秒；0 = 未放宽）。补读很可能落在退出路径上：
     * 主站中止时先清 observer_running、再 join，而那一刻正是唯一一次能读到故障现场的
     * 机会——所以这一次补读不被 observer_running 挡住，改由本字段给的预算封顶。
     * 窗口外的一切读数仍照原样被 observer_running 拦下。见 session_observer_thread.c 的
     * observer_read_permitted / observer_service_first_mismatch。
     */
    volatile uint64_t observer_final_read_deadline_ns;
    /* 观测线程是否已经跑完线程函数。只负责"先看一眼"——真正回收线程仍然是 pthread_join，
     * 所以这里不需要比 running 更强的同步。有了它，停机序言才能把 join 拆成
     * "置标志 → 每周期看一眼 → 回收"三段，中间照常发帧。 */
    volatile bool observer_exited;
    /*
     * 任意对象 SDO 读的交接（命令口 `sdo_read`）。
     *
     * 命令在周期线程里被解析，但邮箱往返必须由观测线程做——周期线程上任何一次
     * SDO 都会挤占周期预算，这正是 status 只读快照的原因。
     *
     * 交接用代次而不是标志位：周期线程填好请求字段后把 generation 加一（release），
     * 观测线程看到代次变化就读请求、做完读、把 completed_generation 写成同一个数
     * （release）。周期线程只在两者相等时取结果，所以一次读失败/迟到不会把结果
     * 错配到下一次请求上。未完成期间周期线程不再提交新代次（见 sdo_read_pending）。
     */
    _Atomic uint32_t sdo_read_generation;
    _Atomic uint32_t sdo_read_completed_generation;
    uint16_t sdo_read_slave;
    uint16_t sdo_read_index;
    uint8_t sdo_read_subindex;
    int sdo_read_wkc;
    int sdo_read_size;
    uint8_t sdo_read_data[32];
    /* 以下三个只有周期线程读写。 */
    bool sdo_read_pending;
    uint32_t sdo_read_pending_generation;
    uint64_t sdo_read_deadline_ns;
    bool sdo_read_timed_out;
    /*
     * 在线 AL 状态（命令口 `al`）的交接。形状与上面的 sdo_read 相同：周期线程
     * 写请求、抬代次；观测线程按映射后的总线位置逐台读 AL status 与状态码，
     * 写完结果后把 completed_generation 抬到同一个数。
     *
     * 每位从站两次 FPRD，不走 ecx_readstate：后者在广播读不齐时会退化成每台
     * 一次、每次 EC_TIMEOUTRET（2 ms），一次请求能把 12 轴变成 24 ms 的尾部。
     * 这里每次读的超时由观测线程给定（al_read.c 的宏），且不在周期线程上执行。
     */
    _Atomic uint32_t al_read_generation;
    _Atomic uint32_t al_read_completed_generation;
    size_t al_read_axis_count;
    uint16_t al_read_bus[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    bool al_read_state_read[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    bool al_read_code_read[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    uint16_t al_read_state[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    uint16_t al_read_code[EMASTER_RUNTIME_FAILURE_MAX_AXES];
    /* 以下只有周期线程读写。 */
    bool al_read_pending;
    uint32_t al_read_pending_generation;
    uint64_t al_read_deadline_ns;
    bool al_read_timed_out;
    /*
     * 慢速遥测快照（SDO 轮询拿到的电流/电压/温度/速度/错误码）。
     *
     * 取代原先"观测线程加锁写 session->axes[]、周期线程加锁抄一遍"的做法：那把锁
     * 没有 PRIO_INHERIT，而持锁的观测线程会在锁内做 fprintf 和邮箱往返，周期线程等
     * 它就成了实时路径上唯一一处**无界**等待。现在写者（观测线程）只做两次序号存
     * 和一次屏障，读者（停机后回填报告的 flush_slow、处理 status 命令时的周期线程）
     * 有界重试两次，写者永不等待。
     *
     * 内联而不是堆分配：整个快照约 600 B，而本结构本来就是栈局部变量；对比之下
     * observation_ring 有 108 KiB，那个才必须上堆。内联顺带消掉了"什么时候分配、
     * 谁来释放、线程启动前有没有初始化"这一整类问题。
     *
     * 注意它与 observation_ring 的开关**无关**：报告里的这几列一直都有，不能因为
     * 观测通道开关关着就消失。
     */
    emaster_observation_slow_t observation_slow;
    /*
     * 观测通道的环形缓冲。开关关闭时为 NULL，周期路径上只有一次指针判空。
     *
     * 不在本结构里内联而用指针：缓冲是 256 槽 × 432 B ≈ 108 KiB，而本结构是
     * emaster_soem_control_session() 的栈局部变量。内联进来会让单个会话的栈占用
     * 再涨一百多 KB——在默认 8 MB 的主线程栈上不会立刻出事，但这是个没人会再注意到
     * 的增长。堆上一次分配，生命周期与会话相同。
     */
    emaster_observation_ring_t *observation_ring;
    /*
     * 只读套接字服务器。它的监听线程在周期线程之外读 observation_ring，
     * 因此**必须先销毁它再释放缓冲**，见 observation_close。
     */
    emaster_observation_server_t *observation_server;
    /* 上一帧的周期号，用于判定本拍相对上一帧是不是跳了拍（CYCLE_GAP）。 */
    uint64_t observation_last_cycle;
    bool observation_last_cycle_valid;
} emaster_soem_session_t;

/*
 * 建立观测通道的环形缓冲。返回 false 时通道未启用（开关关闭或分配失败），
 * 会话照常运行——观测是旁路，不能因为它启动失败就让控制回路停摆。
 */
bool emaster_soem_session_observation_open(emaster_soem_session_t *session);

/* 释放环形缓冲并把报告字段归位。可重复调用。 */
void emaster_soem_session_observation_close(emaster_soem_session_t *session);

/*
 * 发布本拍观测。**周期线程专用**，wait-free、不取锁、不分配。
 *
 * 必须在轴解码循环之后调用：此处 axes[] 里的反馈是本拍刚解出来的，而
 * control_word/target_position 是本拍**之前**由协调器写下的，也就是此刻真正在
 * 总线上生效的那一份输出。这个配对不是巧合——反馈落在这拍、指令是上一拍算的，
 * 而上一拍算的指令正好在这一拍驱动着电机。策略要的"看着这个状态做了那个动作"
 * 就是这个配对；用本拍还没算出来的指令去配本拍的状态反而不成立。
 */
void emaster_soem_session_observation_publish(emaster_soem_session_t *session,
                                              uint64_t now_ns,
                                              uint64_t deadline_ns);

/*
 * 第 axis_index 个配置轴对应总线上哪个从站（SOEM slavelist 下标，1 基）。
 *
 * 别再写 axis_index + 1U。那只在"接线顺序与配置顺序一致"时才碰巧正确，而
 * emaster_soem_session_map_topology 是按身份（vendor/product/revision）在发现表里
 * 找匹配的，本来就允许从站跳跃或与配置顺序不同。映射结果存在 axes[].position，
 * 它是这个问题的唯一真相。位置在会话配置期写一次，此后只读，观测线程读它安全。
 *
 * 前提：仅在 emaster_soem_session_configure 走完映射之后调用；映射失败会让会话在
 * 配置期就终止，所以此后 position 必为非零的真实总线位置（0 是广播/邮箱从站）。
 */
static inline uint16_t emaster_soem_session_axis_slave(
    const emaster_soem_session_t *session,
    size_t axis_index)
{
    return session->axes[axis_index].position;
}

/* 原子更新会话状态并通知应用层；通知回调不得阻塞周期线程 */
void emaster_soem_session_set_state(
    emaster_soem_session_t *session,
    emaster_control_state_t state,
    emaster_control_session_status_t status);

/* 锁存会话的首个功能失败类别，并转换为统一安全门原因 */
void emaster_soem_session_latch_failure(
    emaster_soem_session_t *session,
    emaster_control_session_status_t status);

/* 按运行模式读写轴目标和反馈，防止把速度或转矩冒充位置字段。 */
bool emaster_soem_axis_set_feedback(const emaster_session_axis_plan_t *plan,
                                    emaster_control_session_axis_result_t *axis,
                                    int32_t value);
int32_t emaster_soem_axis_target_value(const emaster_session_axis_plan_t *plan,
                                       const emaster_control_session_axis_result_t *axis);
bool emaster_soem_axis_set_target_value(const emaster_session_axis_plan_t *plan,
                                        emaster_control_session_axis_result_t *axis,
                                        int32_t value);

/* 运行监督器集中处理首错、反馈发布和整组轴安全门 */
void emaster_soem_session_note_runtime_failure(
    emaster_soem_session_t *session,
    emaster_control_session_status_t status,
    emaster_control_session_status_t *first_status);
emaster_control_session_status_t emaster_soem_session_publish_feedback(
    emaster_soem_session_t *session,
    emaster_control_session_status_t status);
/* 周期超时处理：先记账（每轴 deadline_missed_count），再按容错策略尝试重新对齐。
 * 交换函数末尾与循环顶部的同名检查是同一个条件，必须共用这两个入口，否则同一次
 * 超时会因检出位置不同而结局相反（一处可恢复、另一处直接终止且不留现场）。 */
void emaster_soem_session_note_deadline_missed(emaster_soem_session_t *session);
bool emaster_soem_session_try_deadline_recovery(emaster_soem_session_t *session);
/* 环境变量开关：只认写明的几种真值（1/on/true/yes，大小写不敏感）。
 * 停机序言的快路径与周期内首次不符的 AL 读取都用它做对照实验的开关，
 * 因此放在这里共用一份，不各自复制。 */
bool emaster_soem_env_flag_enabled(const char *name);
/* 默认打开的开关用它：变量没设算开，只有显式写成 0/off/false/no 才算关。 */
bool emaster_soem_env_flag_disabled(const char *name);
emaster_control_session_status_t emaster_soem_session_position_target_step(
    emaster_soem_session_t *session,
    bool *updated);
emaster_control_session_status_t emaster_soem_session_apply_safety(
    emaster_soem_session_t *session,
    bool feedback_valid,
    bool all_modes_confirmed,
    emaster_control_session_status_t current_status,
    bool *denied);
/*
 * P12.1: 停机请求的**唯一读点**——回调或命令口标志，任一为真即为真。安全门与
 * 启动阶段都走这个 accessor，全仓不许再出现第二个 `->stop_requested(` 调用点；
 * 两个读点各读一路，就是这次要修的那个缺陷本身。
 */
bool emaster_soem_session_stop_requested(const emaster_soem_session_t *session);
/*
 * P12.1: 命令口请求停机。只置标志，不直接终止、不自己发安全停机帧——真正的停机
 * 由安全门在下一拍判定后走与 SIGINT 完全相同的那段代码，报告里两边只有一个差别：
 * stop_source。source 先写者赢，免得同一拍里命令与回调互相覆盖。
 */
void emaster_soem_session_request_stop(emaster_soem_session_t *session,
                                       emaster_stop_source_t source);

/* 非周期阶段：发现、PDO 布局、SDO 初始化和 DC 配置，最终到达 SAFE-OP。 */
emaster_control_session_status_t emaster_soem_session_configure(emaster_soem_session_t *session);
/* 建立周期、锁定初始位置并进入 OP；不会启动变化轨迹。 */
emaster_control_session_status_t emaster_soem_session_start(emaster_soem_session_t *session);
/* 一次周期交换只负责定时、传输和观测，不规划控制字或运动目标。 */
emaster_control_session_status_t emaster_soem_session_exchange(emaster_soem_session_t *session,
                                                               emaster_audit_phase_t phase);
/* P11.3: 一次寄存器 FPRD 在周期预算里能分到多少微秒（0 = 额度不足，不该读）。
 * 与周期内的诊断读同一口径，启动阶段的交接读也走它——两处若各算一份，改了周期或
 * 轴数之后必然漂开，而漂开的那一份不会有任何东西报错。 */
uint32_t emaster_soem_session_fprd_budget_us(const emaster_soem_session_t *session,
                                             int frame_timeout_us);
/* 将周期反馈交给独立控制模块，生成下周期全轴输出。 */
emaster_control_session_status_t emaster_soem_session_run(emaster_soem_session_t *session);
/* 统一执行停用、诊断和总线关闭；不会覆盖首次运行失败。 */
void emaster_soem_session_shutdown(emaster_soem_session_t *session);
/* 运行时切换运动配置：重新初始化运动轨迹，从当前位置开始。 */
emaster_control_session_status_t emaster_soem_session_switch_motion(
    emaster_soem_session_t *session,
    const emaster_motion_profile_t *new_profile);

/* P4.5: 线程安全的错误环访问包装。加锁后调用 ecx_poperror()，保护并发访问。
 * 返回值：true = 成功弹出错误，false = 错误环为空或互斥锁失败。 */
bool emaster_soem_pop_error_safe(emaster_soem_session_t *session, ec_errort *error);

/* P9.2: 取空错误环并逐条记进报告（soem_error_count / soem_errors[]）。
 * 周期回路每拍调一次，停机收尾再调一次；空环时不取锁，只比一次头尾。
 * 没有它，环里唯一带时间戳和 abort 码的那条记录没人在运行期取用。 */
void emaster_soem_drain_errors(emaster_soem_session_t *session);

/* P4.3: SDO 慢速观测线程管理 */
bool emaster_soem_session_start_observer(emaster_soem_session_t *session);
void emaster_soem_session_stop_observer(emaster_soem_session_t *session);
/* 三段式停机（停机序言融入周期时用）：置标志不阻塞 / 只看一眼 / 回收线程。
 * stop_observer = request + reap；只有在 observer_exited 为真之后 reap 才不阻塞。 */
void emaster_soem_session_request_observer_stop(emaster_soem_session_t *session);
bool emaster_soem_session_observer_exited(const emaster_soem_session_t *session);
void emaster_soem_session_reap_observer(emaster_soem_session_t *session);

/*
 * 把慢速快照回填进报告字段。**必须在观测线程 join 之后调用**（reap 里就是那一点）：
 * 回填读的是快照，而报告序列化读的是 session->axes[]，这一步是两者之间唯一的桥。
 *
 * 只在停机时做一次是有意的。原先那条路（周期线程每拍加锁抄一遍）建立了"报告字段
 * 始终是最新值"的假象，代价是实时路径上的一把无继承优先级锁；而报告本身是停机后
 * 才落盘的，运行期的中间值没有任何消费者。
 */
void emaster_soem_session_observation_flush_slow(emaster_soem_session_t *session);

/* 拓扑映射：动态从站发现和轴匹配 */
typedef struct {
    uint16_t bus_position;
    uint32_t vendor_id;
    uint32_t product_code;
    uint32_t revision;
    /* 0x1018:04 只在这一份拓扑至少登记了一个序列号时才读。 */
    bool serial_number_read;
    uint32_t serial_number;
    bool assigned;
} emaster_discovered_slave_t;

bool emaster_soem_session_map_topology(
    emaster_soem_session_t *session,
    int slave_count,
    emaster_discovered_slave_t *discovered);

/*
 * WKC 归因：进 OP 后采一次各从站的错误计数基线；短帧出现时再采一次并求差。
 * 两者都只读寄存器，不在正常周期路径上。
 */
void emaster_soem_session_wkc_baseline_capture(emaster_soem_session_t *session);
/* 观测线程调用：消费一次归因请求（实时线程只置标志，不做 I/O）。 */
void emaster_soem_session_wkc_attribution_finalize(emaster_soem_session_t *session);

#endif
