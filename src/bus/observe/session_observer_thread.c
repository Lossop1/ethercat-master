#include "session_internal.h"

#include "emaster/thread_sched.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/*
 * P4.3: SDO 慢速观测线程
 *
 * 架构：独立非 RT 线程，50ms 轮询周期
 * 功能：按设备配置声明的慢速遥测清单（设备配置的 slow_telemetry 字段），对每个
 *   从站逐条读取其语义属于周期遥测的供应商对象；对象号、宽度和单位都来自配置，通用代码
 *   不写死任何供应商对象号。清单缺省即不读，行为与每次读失败一致。
 * 数据存储：按条目的 semantic 写进本轮快照（emaster_observation_slow_axis_t），
 *   一轮结束后整体发布到 session->observation_slow。**不写 session->axes[]**，
 *   因此不需要与周期线程同步任何东西。
 * 线程安全：慢速量走 seqlock（写者只做两次序号存 + 一次屏障，从不等待读者）；
 *   sm2_/sm3_ 同步探针字段只有本线程写、只在 join 之后被读，靠 join 建立的
 *   happens-before 就够，不加锁。
 *
 * 另有一个低频探针：每 OBSERVER_SYNC_PROBE_INTERVAL 轮读一次 1C32/1C33 的同步违例
 * 计数器，记录运行期"首次读到非零"的时刻。停机后那一次读回答不了驱动器是什么时候
 * 带上同步错误的（见 control_session.h 的字段说明）。
 */

/*
 * 停机序言里观测线程的收尾（pthread_join）是唯一的长阻塞，而主线程在 join 期间
 * 不发送任何过程数据。驱动器靠过程数据的持续性维持 OP：一次迭代原本是 21 次邮箱
 * 往返加 50ms 睡眠，最坏上百毫秒，足以触发驱动器的同步监督（AL status code 0x1A）
 * 让三个驱动器一起掉出 OP。2026-09-14 台架证据：停机入口三轴 AL=8 / 0x0000，
 * 安全停机前（join 之后、第一个停机帧之前）三轴 AL=20 / 0x001A。
 *
 * 因此停止标志在每次读之前检查一次，把 join 的等待上限压到单次 SDO 往返；
 * 观测读的邮箱超时也从 EC_TIMEOUTRXM（700ms）收紧到 OBSERVER_MAILBOX_TIMEOUT_US，
 * 让这个上限真正有界。正常往返约 3ms，30ms 已有约十倍裕量；诊断样本读不到就按
 * 未读到记（快照里该轴 valid=false），不值得拿驱动器掉出 OP 去换。
 */
#define OBSERVER_MAILBOX_TIMEOUT_US 30000

/*
 * 同步诊断探针的读取间隔（轮，约 106ms/轮，即约 5s）。不像其它样本一样每轮读：
 * 1C32/1C33 各有 4 个子索引，三轴合计每轮多 24 次邮箱往返，而现有整个轮迭代只有
 * 21 次（21 → 45 次，翻倍以上）。邮箱流量本身会加重驱动器的 SM2 事件丢失
 * （同一部署的 A/B：有流量时三轴一起掉出 OP，没有流量时只有 DC 参考从站掉出），
 * 仪表不得改变被观测的量级。摊到 50 轮以后不到 3%，5s 的分辨率也足够回答
 * "丢失是运行期攒的还是停机瞬间才出现的"。
 */
#define OBSERVER_SYNC_PROBE_INTERVAL 50U

/*
 * 首次不符现场补读的总预算。12 轴 × 2 个对象 × 4 个子索引 = 96 次邮箱往返，实测单次
 * 约 2.7 ms，合起来约 260 ms；留出余量。它只在中止路径上花，且是"读得到故障现场"
 * 与"停机多花 0.3 秒"之间的取舍——读不到就永远只能是猜测。
 */
#define OBSERVER_FIRST_MISMATCH_BUDGET_MS 400U

/*
 * P11.3: 观测线程的栈尺寸，必须显式指定，不能吃默认的 8 MB。
 *
 * 交接段把"建观测线程"切成单独一片塞进 OP 请求循环之后，该片实测 558/598/726/859 µs
 * （四轮台架），单片跨过 1 ms 栅格点，开局那次截止期错失在第四轮复发。这笔开销不是
 * pthread_create 本身——同口径的独立探针里，把它放在谁都不干的进程里量，中位数只有
 * 5.6 µs——而是**首次 mmap 一块全新线程栈、再在 mlockall(MCL_FUTURE) 下把它锁住**。
 * 观测线程每次会话只创建一次，所以永远吃不到 glibc 的栈缓存复用，每次都付全价。
 *
 * 探针实测（每个尺寸 8 个进程，每进程只创建一次线程，口径与主站逐字相同）：
 *   默认 8 MB  258/625/690/698/709/731/763/871 µs
 *   1 MB       219–278 µs
 *   512 KB     139–171 µs
 *   256 KB      99–127 µs
 * 开销与栈尺寸成正比，且 8 MB 那一行正好落在台架实测的区间里——两处证据指向同一笔。
 *
 * 取 256 KB：交接片必须与同一拍的其它尾部开销共同装进一个周期（收包实测约 104 µs，
 * 错误计数器 FPRD 最坏 563 µs），256 KB 的约 110 µs 留出足够余量，而按 1 MB 的约
 * 250 µs 计最坏一档就要 919 µs，太贴边。
 *
 * 按溢出风险核对：本线程只跑邮箱 SDO 读，路径上最大的栈对象是 SOEM 的报文缓冲
 * ec_mbxbuft（EC_MAXMBX = 1486 字节，外部依赖的编译期取值），现场上不超过几块；
 * 函数自身的栈上数组按 OBSERVER_TELEMETRY_CACHE_MAX = 16 条给出，几 KB 量级。
 * 256 KB 是该量级的近百倍。
 */
#define OBSERVER_THREAD_STACK_BYTES (256U * 1024U)

/* 1C32（输出 SM）/1C33（输入 SM）的同步违例计数器子集，字段与 sm2/sm3_diagnostic 同义。 */
typedef struct
{
    uint16_t sm_event_missed;
    uint16_t cycle_time_too_small;
    uint16_t shift_time_too_short;
    bool sync_error;
} observer_sync_probe_t;

static uint64_t observer_now_ns(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    {
        return 0U;
    }
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

/* 进入一个相位：记住相位类别与起点。相位起点是反推"标志落下那一刻线程在做什么"的依据。 */
static void observer_enter_phase(emaster_soem_session_t *session, int phase)
{
    session->report->observer_stop.phase = phase;
    session->report->observer_stop.phase_begin_ns = observer_now_ns();
}

/*
 * 记下"观测线程第一次看见停止标志"这一刻。只记第一次：后面的检查点都在收尾路径上，
 * 再记就把相位覆盖成收尾时的相位了。
 *
 * 相位是反推出来的，不是猜的：标志时刻（主线程写）落在当前相位区间内，才把当前相位
 * 记成"标志落下时线程在做什么"；否则说明标志落在更早的相位里，而更早的相位已经被覆盖，
 * 记 UNKNOWN。这个区分是这套仪表的核心——join 的双峰只可能来自"相位不同"。
 */
static void observer_note_stop(emaster_soem_session_t *session, int site)
{
    emaster_observer_stop_trace_t *trace = &session->report->observer_stop;

    if (trace->stop_seen_ns != 0U)
    {
        return;
    }
    trace->stop_seen_ns = observer_now_ns();
    trace->stop_site = site;
    trace->stop_axis = trace->current_axis;
    trace->stop_iteration = trace->iteration_count;
    trace->stop_phase = EMASTER_OBSERVER_PHASE_UNKNOWN;
    trace->stop_phase_begin_ns = 0U;
    if (trace->stop_flag_ns != 0U && trace->stop_flag_ns >= trace->phase_begin_ns &&
        trace->phase_begin_ns != 0U)
    {
        trace->stop_phase = trace->phase;
        trace->stop_phase_begin_ns = trace->phase_begin_ns;
    }
}

/*
 * 邮箱读是否放行。正常情况由 observer_running 说；首次不符补读那一次是例外——
 * 主站中止路径会先清 observer_running 再 join，而那一刻正是唯一一次能读到故障现场
 * 的机会，所以这一次改由观察窗口（observer_final_read_deadline_ns）封顶。
 * 两处判断（读入口、读返回后）共用本函数，免得放宽只做了一半。
 */
static bool observer_read_permitted(emaster_soem_session_t *session)
{
    if (session->observer_running)
    {
        return true;
    }
    return session->observer_final_read_deadline_ns != 0U &&
           observer_now_ns() < session->observer_final_read_deadline_ns;
}

static int observer_sdo_read(emaster_soem_session_t *session, uint16_t slave, uint16_t index,
                             uint8_t subindex, int *size, void *value)
{
    uint64_t start_ns;
    uint64_t end_ns;
    uint64_t duration_ns;
    int wkc;

    if (!observer_read_permitted(session))
    {
        /* 在读入口发现：标志落在两次读之间（上一次读返回后没有被立刻看到）。 */
        observer_note_stop(session, EMASTER_OBSERVER_STOP_SITE_BETWEEN);
        return 0; /* 与读失败同义：调用者只按 wkc > 0 判断，不会写入样本。 */
    }
    observer_enter_phase(session, EMASTER_OBSERVER_PHASE_READ);
    start_ns = observer_now_ns();
    wkc = ecx_SDOread(&session->context, slave, index, subindex, FALSE, size, value,
                      OBSERVER_MAILBOX_TIMEOUT_US);
    end_ns = observer_now_ns();
    duration_ns = end_ns > start_ns ? end_ns - start_ns : 0U;
    if (session->report->observer_stop.read_count == 0U ||
        duration_ns > session->report->observer_stop.read_max_ns)
    {
        session->report->observer_stop.read_max_ns = duration_ns;
    }
    session->report->observer_stop.read_count++;
    session->report->observer_stop.read_last_ns = duration_ns;
    if (!observer_read_permitted(session))
    {
        /*
         * 读返回时才发现：标志是在这次邮箱往返期间落下的。这一条与"读入口发现"必须
         * 分开——等待上限从"下一个检查点"变成"这次往返剩下的时间"，这正是 join 的
         * 双峰里那个更长的一峰。
         */
        observer_note_stop(session, EMASTER_OBSERVER_STOP_SITE_MAILBOX);
    }
    return wkc;
}

/* 观测线程缓存本轮遥测读数的上界；超出上界的条目按"本轮未读"处理，不改变其它条目。 */
#define OBSERVER_TELEMETRY_CACHE_MAX 16U

/* 按配置声明的类型给出读取字节宽度；未知类型返回 0，调用者据此跳过读取。 */
static int observer_telemetry_width(emaster_telemetry_type_t type)
{
    switch (type)
    {
        case EMASTER_TELEMETRY_TYPE_U8:
        case EMASTER_TELEMETRY_TYPE_I8:
            return (int)sizeof(uint8_t);
        case EMASTER_TELEMETRY_TYPE_U16:
        case EMASTER_TELEMETRY_TYPE_I16:
            return (int)sizeof(uint16_t);
        case EMASTER_TELEMETRY_TYPE_U32:
        case EMASTER_TELEMETRY_TYPE_I32:
            return (int)sizeof(uint32_t);
    }
    return 0;
}

/*
 * 把读到的原始字节解码成带符号的 64 位中间值。此前的代码把各宽度的原生整型直接交给
 * ecx_SDOread，这里的 memcpy 保持同样的"字节按本机字节序解释成该宽度"的语义。
 */
static int64_t observer_decode_telemetry(const uint8_t *buffer, emaster_telemetry_type_t type)
{
    switch (type)
    {
        case EMASTER_TELEMETRY_TYPE_U8:
            return (int64_t)buffer[0];
        case EMASTER_TELEMETRY_TYPE_I8:
        {
            int8_t value;
            memcpy(&value, buffer, sizeof(value));
            return (int64_t)value;
        }
        case EMASTER_TELEMETRY_TYPE_U16:
        {
            uint16_t value;
            memcpy(&value, buffer, sizeof(value));
            return (int64_t)value;
        }
        case EMASTER_TELEMETRY_TYPE_I16:
        {
            int16_t value;
            memcpy(&value, buffer, sizeof(value));
            return (int64_t)value;
        }
        case EMASTER_TELEMETRY_TYPE_U32:
        {
            uint32_t value;
            memcpy(&value, buffer, sizeof(value));
            return (int64_t)value;
        }
        case EMASTER_TELEMETRY_TYPE_I32:
        {
            int32_t value;
            memcpy(&value, buffer, sizeof(value));
            return (int64_t)value;
        }
    }
    return 0;
}

/*
 * 观测线程只周期读取属于遥测的语义。扩展/伺服错误码由停机诊断
 * （emaster_session_observer_read_drive）按同一份清单读取：这里再读一遍会多出邮箱往返，
 * 而邮箱流量本身会加重驱动器的 SM2 事件丢失，仪表不得改变被观测对象的量级。
 */
static bool observer_telemetry_is_observed(emaster_telemetry_semantic_t semantic)
{
    switch (semantic)
    {
        case EMASTER_TELEMETRY_ACTUAL_CURRENT:
        case EMASTER_TELEMETRY_ERROR_CODE:
        case EMASTER_TELEMETRY_BUS_VOLTAGE:
        case EMASTER_TELEMETRY_MOSFET_TEMPERATURE:
        case EMASTER_TELEMETRY_MOTOR_TEMPERATURE:
        case EMASTER_TELEMETRY_ACTUAL_VELOCITY:
        case EMASTER_TELEMETRY_TARGET_VELOCITY:
        case EMASTER_TELEMETRY_TARGET_POSITION_READBACK:
        /* 配置型对象也在这里读一遍：0x6072 是主站进 OP 时写进去的，运行时是多少
         * 只有 OP 期间的读数答得了。 */
        case EMASTER_TELEMETRY_MAX_TORQUE:
        case EMASTER_TELEMETRY_MAX_MOTOR_SPEED:
        /*
         * 0x203E/0x203F 也进运行期读取（P12.52）。它们此前被排除，理由是"停机诊断
         * 已经按同一份清单读过，这里再读一遍只会多出邮箱往返"。代价是：**运行中
         * 厂商在报什么错，终端上一条都看不到**——而排查"轴不动"时那正是最该看的
         * 两个数（CiA402 的 603F 只是标准错误码，厂商的具体原因在 0x203E/0x203F）。
         * 邮箱流量的顾虑成立，所以代价要写在这里：这一改让每轴每轮的 SDO 条数
         * 从 12 条增到 14 条，若 A/B 显示它本身加重了 SM2 事件丢失，应当把语义
         * 从设备配置的 slow_telemetry 里删掉，而不是改这个开关。
         */
        case EMASTER_TELEMETRY_EXTENDED_ERROR_CODE:
        case EMASTER_TELEMETRY_SERVO_ERROR_CODE:
            return true;
        case EMASTER_TELEMETRY_NONE:
            return false;
    }
    return false;
}

/*
 * 把一条遥测读数写进本轮快照里它对应的槽位。读失败只清 valid，字段保留上一轮的值，
 * 与"这一条没读到"同义；没有对应槽位的语义不写任何字段。
 *
 * 写的是**本轮的局部快照**（emaster_observation_slow_axis_t），不是 session->axes[]：
 * 快照在本轮轴循环结束后整体发布一次，于是"同一快照里所有轴同源"由发布粒度保证，
 * 而不是靠逐字段加锁去凑。
 */
static void observer_store_telemetry(emaster_observation_slow_axis_t *slot,
                                     const emaster_slow_telemetry_t *entry, int wkc,
                                     int64_t value, bool *axis_valid)
{
    bool succeeded = wkc > 0;

    if (succeeded)
    {
        /* 一轴一条读到了就算这一轴本轮活着：valid 说的是"这轴本轮读没读到"，
         * 不是"每个字段都读到了"——后者会把单条偶发失败记成整轴无数据。 */
        *axis_valid = true;
    }

    switch (entry->semantic)
    {
        case EMASTER_TELEMETRY_ACTUAL_CURRENT:
            if (succeeded)
            {
                slot->actual_current = (int32_t)value;
                slot->actual_current_last_read_ns = observer_now_ns();
            }
            break;
        case EMASTER_TELEMETRY_ERROR_CODE:
            if (succeeded)
            {
                slot->error_code = (uint16_t)value;
                /*
                 * 603F 单独打一个时间戳（P12.17）。轴级的 last_read_ns 只在下面
                 * "这一轴本轮读到过"时打，粒度是轴；而报告要回答"驱动器是多久以前
                 * 报的这个错"，用的是这一条 SDO 的自己时刻。读到 0x0000 也算读到，
                 * 所以打戳与取值同在一个 succeeded 分支里，不额外要求值非零。
                 */
                slot->error_code_last_read_ns = observer_now_ns();
            }
            break;
        case EMASTER_TELEMETRY_BUS_VOLTAGE:
            if (succeeded)
            {
                slot->dc_link_voltage = (int32_t)value;
                slot->dc_link_voltage_last_read_ns = observer_now_ns();
            }
            break;
        case EMASTER_TELEMETRY_MOSFET_TEMPERATURE:
            if (succeeded)
            {
                slot->mosfet_temperature = (int32_t)value;
                slot->mosfet_temperature_last_read_ns = observer_now_ns();
            }
            break;
        case EMASTER_TELEMETRY_MOTOR_TEMPERATURE:
            if (succeeded)
            {
                slot->motor_temperature = (int32_t)value;
                slot->motor_temperature_last_read_ns = observer_now_ns();
            }
            break;
        case EMASTER_TELEMETRY_ACTUAL_VELOCITY:
            if (succeeded)
            {
                slot->motor_speed = (int32_t)value;
                slot->motor_speed_last_read_ns = observer_now_ns();
            }
            break;
        case EMASTER_TELEMETRY_TARGET_VELOCITY:
            if (succeeded)
            {
                slot->speed_command = (int32_t)value;
                slot->speed_command_last_read_ns = observer_now_ns();
            }
            break;
        case EMASTER_TELEMETRY_TARGET_POSITION_READBACK:
            if (succeeded)
            {
                slot->target_position_readback = (int32_t)value;
                /*
                 * 与 603F 同理打**字段级**戳（P12.41）。这一条的值本身在运动中是连续变的，
                 * 但读失败留下的旧值是静止的——"静止"正是我们要判成"目标没送到"的那个形状。
                 * 光靠值分不开，所以判据落在时间戳上。
                 */
                slot->target_position_readback_last_read_ns = observer_now_ns();
            }
            break;
        /*
         * 0x6072/0x6080 进快照（P12.50）。原先它们只落审计段，理由是"静态配置值，
         * 停机后那次读已经覆盖报告侧"——那个理由对**报告**成立，对**运行中判因**不成立：
         * "轴被限幅卡住不动"这个假设只能在 OP 运行期间当场排掉，事后再读到的值分不清
         * 是运行时如此还是停机时被谁改过。两条共用一个时间戳，理由见 slow.h。
         */
        case EMASTER_TELEMETRY_MAX_TORQUE:
            if (succeeded)
            {
                slot->max_torque = (int32_t)value;
                slot->max_limits_last_read_ns = observer_now_ns();
            }
            break;
        case EMASTER_TELEMETRY_MAX_MOTOR_SPEED:
            if (succeeded)
            {
                slot->max_motor_speed = (int32_t)value;
                slot->max_limits_last_read_ns = observer_now_ns();
            }
            break;
        case EMASTER_TELEMETRY_EXTENDED_ERROR_CODE:
            if (succeeded)
            {
                slot->extended_error_code = (uint32_t)value;
                slot->vendor_error_last_read_ns = observer_now_ns();
            }
            break;
        case EMASTER_TELEMETRY_SERVO_ERROR_CODE:
            if (succeeded)
            {
                slot->servo_error_code = (uint32_t)value;
                slot->vendor_error_last_read_ns = observer_now_ns();
            }
            break;
        case EMASTER_TELEMETRY_NONE:
            /* 没有对应槽位；本函数不写任何字段。 */
            break;
    }
}

/* 打印一条遥测读数的完整现场：名称、对象地址、wkc 与解码值（附配置声明的单位）。 */
static void observer_print_telemetry_entry(FILE *stream, const emaster_slow_telemetry_t *entry,
                                           int wkc, int64_t value)
{
    fprintf(stream, "  %s(0x%04X:%02X) wkc=%d val=%" PRIi64, entry->name, (unsigned)entry->index,
            (unsigned)entry->subindex, wkc, value);
    if (entry->unit != NULL && entry->unit[0] != '\0')
    {
        fprintf(stream, " %s", entry->unit);
    }
    fputc('\n', stream);
}

/* 打印一条遥测读数的紧凑形式，供单行周期日志使用。 */
static void observer_print_telemetry_value(FILE *stream, const emaster_slow_telemetry_t *entry,
                                           int64_t value)
{
    fprintf(stream, "%s=%" PRIi64, entry->name, value);
    if (entry->unit != NULL && entry->unit[0] != '\0')
    {
        fprintf(stream, " %s", entry->unit);
    }
}

/*
 * 读一个同步管理参数对象的四个子索引。任一子索引读失败即整体作废，不写入半份样本
 * （11=SM 事件丢失，12=周期时间过小，13=移位时间过短，32=同步错误位）。
 */
static bool observer_read_sync_counters(emaster_soem_session_t *session, uint16_t slave,
                                        uint16_t index, observer_sync_probe_t *probe)
{
    uint16_t sm_event_missed = 0U;
    uint16_t cycle_time_too_small = 0U;
    uint16_t shift_time_too_short = 0U;
    uint8_t sync_error = 0U;
    int size;

    size = (int)sizeof(sm_event_missed);
    if (observer_sdo_read(session, slave, index, UINT8_C(11), &size, &sm_event_missed) <= 0)
    {
        return false;
    }
    size = (int)sizeof(cycle_time_too_small);
    if (observer_sdo_read(session, slave, index, UINT8_C(12), &size, &cycle_time_too_small) <= 0)
    {
        return false;
    }
    size = (int)sizeof(shift_time_too_short);
    if (observer_sdo_read(session, slave, index, UINT8_C(13), &size, &shift_time_too_short) <= 0)
    {
        return false;
    }
    size = (int)sizeof(sync_error);
    if (observer_sdo_read(session, slave, index, UINT8_C(32), &size, &sync_error) <= 0)
    {
        return false;
    }
    probe->sm_event_missed = sm_event_missed;
    probe->cycle_time_too_small = cycle_time_too_small;
    probe->shift_time_too_short = shift_time_too_short;
    probe->sync_error = sync_error != 0U;
    return true;
}

/*
 * 记一次探针结果：第一次读到任何非零（含"周期时间过小""移位时间过短"两个方向）时留下
 * 交换号与该时刻的读数，之后只更新最后一次读数。不取锁：这些字段是本线程私有的，
 * 唯一的读者在 join 之后（见文件头）。
 * 返回 true 表示这次就是首次非零，调用者据此打印一次日志。
 */
static bool observer_record_sync_probe(uint64_t *first_error_exchange,
                                       uint16_t *first_error_missed,
                                       bool *first_error_sync_error, uint16_t *last_missed,
                                       bool *last_sync_error, const observer_sync_probe_t *probe,
                                       uint64_t exchange)
{
    bool any_nonzero = probe->sync_error || probe->sm_event_missed != 0U ||
                       probe->cycle_time_too_small != 0U || probe->shift_time_too_short != 0U;
    bool recorded = false;

    if (*first_error_exchange == 0U && any_nonzero)
    {
        *first_error_exchange = exchange;
        *first_error_missed = probe->sm_event_missed;
        *first_error_sync_error = probe->sync_error;
        recorded = true;
    }
    *last_missed = probe->sm_event_missed;
    *last_sync_error = probe->sync_error;
    return recorded;
}

/*
 * 首次 WKC 不符的故障现场补读：逐轴 AL + 逐轴 1C32/1C33 计数器，一次做完、同一坐标。
 *
 * 触发条件只有第一次：周期线程那次有界广播读没读齐（或状态不一致）时会置
 * first_mismatch_detail_wanted；而这个标志在报告里只有一处落点
 * （session_exchange.c 的 record_first_mismatch_scene 只认首次不符），所以最多服务一次。
 *
 * AL 先读、计数器后读：AL 便宜且判**性质**（还在 OP / 已掉 SAFE-OP），计数器贵且判**量级**。
 * 预算不够时先丢的是量级，不是性质。
 *
 * 本函数**允许在 observer_running 已清之后运行**：中止路径先停观测线程再 join，而那正是
 * 唯一一次能读到故障现场的时刻。放宽由 observer_final_read_deadline_ns 单独给，且整体
 * 有界（OBSERVER_FIRST_MISMATCH_BUDGET_MS）；窗口一过，后续读数照旧被 observer_running 拦下。
 */
static void observer_service_first_mismatch(emaster_soem_session_t *session)
{
    if (!session->first_mismatch_detail_wanted)
    {
        return;
    }
    session->first_mismatch_detail_wanted = false;
    session->observer_final_read_deadline_ns =
        observer_now_ns() + (uint64_t)OBSERVER_FIRST_MISMATCH_BUDGET_MS * UINT64_C(1000000);

    ecx_readstate(&session->context);
    for (size_t axis = 0U; axis < session->plan->axis_count; ++axis)
    {
        emaster_control_session_axis_result_t *result = &session->axes[axis];
        const uint16_t slave_position = emaster_soem_session_axis_slave(session, axis);
        const ec_slavet *slave = &session->context.slavelist[slave_position];
        observer_sync_probe_t sm2_probe;
        observer_sync_probe_t sm3_probe;

        result->first_mismatch_al_read = true;
        result->first_mismatch_al_state = slave->state;
        result->first_mismatch_al_status_code = slave->ALstatuscode;

        memset(&sm2_probe, 0, sizeof(sm2_probe));
        memset(&sm3_probe, 0, sizeof(sm3_probe));
        if (observer_read_sync_counters(session, slave_position, UINT16_C(0x1C32), &sm2_probe))
        {
            result->first_mismatch_sm2.read_succeeded = true;
            result->first_mismatch_sm2.sm_event_missed = sm2_probe.sm_event_missed;
            result->first_mismatch_sm2.cycle_time_too_small = sm2_probe.cycle_time_too_small;
            result->first_mismatch_sm2.shift_time_too_short = sm2_probe.shift_time_too_short;
            result->first_mismatch_sm2.sync_error = sm2_probe.sync_error;
        }
        if (observer_read_sync_counters(session, slave_position, UINT16_C(0x1C33), &sm3_probe))
        {
            result->first_mismatch_sm3.read_succeeded = true;
            result->first_mismatch_sm3.sm_event_missed = sm3_probe.sm_event_missed;
            result->first_mismatch_sm3.cycle_time_too_small = sm3_probe.cycle_time_too_small;
            result->first_mismatch_sm3.shift_time_too_short = sm3_probe.shift_time_too_short;
            result->first_mismatch_sm3.sync_error = sm3_probe.sync_error;
        }
    }
    session->observer_final_read_deadline_ns = 0U;
    printf("[P4.3] 首次不符现场：逐轴 AL 与 1C32/1C33 计数器已由观测线程补读\n");
    fflush(stdout);
}

/*
 * 服务一条来自命令口的任意对象 SDO 读（`sdo_read`）。
 *
 * 周期线程只写请求并抬高代次；这里读到代次变化才碰邮箱，结果写完后把
 * completed_generation 抬到同一个数。代次相等是周期线程取结果的唯一判据，所以
 * 一次被停机截断的读不会把旧结果错配到下一次请求。
 *
 * 即使 observer_running 已清也调用一次：observer_sdo_read 自己在读入口判许可，
 * 不许可时立即返回 0，于是等待方拿到的是一个明确的失败，而不是永远不来的结果。
 */
static void observer_service_sdo_request(emaster_soem_session_t *session,
                                         uint32_t *serviced_generation)
{
    uint32_t generation =
        atomic_load_explicit(&session->sdo_read_generation, memory_order_acquire);
    int size;
    int wkc;

    if (generation == *serviced_generation)
    {
        return;
    }
    size = (int)sizeof(session->sdo_read_data);
    wkc = observer_sdo_read(session, session->sdo_read_slave, session->sdo_read_index,
                            session->sdo_read_subindex, &size, session->sdo_read_data);
    session->sdo_read_wkc = wkc;
    session->sdo_read_size = size;
    atomic_store_explicit(&session->sdo_read_completed_generation, generation,
                          memory_order_release);
    *serviced_generation = generation;
}

/*
 * 在线 AL 状态读（命令口 `al`）。
 *
 * 每台从站两次 FPRD：0x0130（AL status）与 0x0134（AL status code）。超时取 500 µs，
 * 而 EC_TIMEOUTRET 是 2000 µs——台架正常往返在百微秒量级，这个上限足够，又让
 * "12 台全掉"的最坏代价停在 12 ms 而不是 48 ms。慢的是观测线程，不是周期线程。
 *
 * 与 SDO 不同，这里不看 observer_read_permitted：FPRD 不是邮箱，不会改变从站状态；
 * 但观测线程已经收到停止标志时仍跳过——停机窗口里没有理由再花这段时间。结果代次
 * 无论如何都会抬，等待方因此不会永远等一个不来的答复。
 */
#define OBSERVER_AL_READ_TIMEOUT_US 500

static void observer_service_al_request(emaster_soem_session_t *session,
                                        uint32_t *serviced_generation)
{
    uint32_t generation =
        atomic_load_explicit(&session->al_read_generation, memory_order_acquire);
    size_t axis_count;

    if (generation == *serviced_generation)
    {
        return;
    }
    axis_count = session->plan->axis_count;
    if (axis_count > (size_t)EMASTER_RUNTIME_FAILURE_MAX_AXES)
    {
        axis_count = (size_t)EMASTER_RUNTIME_FAILURE_MAX_AXES;
    }
    session->al_read_axis_count = axis_count;
    for (size_t axis = 0U; axis < (size_t)EMASTER_RUNTIME_FAILURE_MAX_AXES; ++axis)
    {
        session->al_read_bus[axis] = 0U;
        session->al_read_state_read[axis] = false;
        session->al_read_code_read[axis] = false;
        session->al_read_state[axis] = 0U;
        session->al_read_code[axis] = 0U;
    }
    if (session->observer_running)
    {
        for (size_t axis = 0U; axis < axis_count; ++axis)
        {
            const uint16_t slave_position =
                emaster_soem_session_axis_slave(session, axis);
            uint16_t raw = 0U;

            session->al_read_bus[axis] = slave_position;
            if (slave_position == 0U || slave_position > session->context.slavecount)
            {
                continue;
            }
            const uint16_t config_address =
                session->context.slavelist[slave_position].configadr;

            if (ecx_FPRD(&session->context.port, config_address, ECT_REG_ALSTAT,
                         (uint16_t)sizeof(raw), &raw, OBSERVER_AL_READ_TIMEOUT_US) > 0)
            {
                session->al_read_state[axis] = etohs(raw);
                session->al_read_state_read[axis] = true;
            }
            raw = 0U;
            if (ecx_FPRD(&session->context.port, config_address, ECT_REG_ALSTATCODE,
                         (uint16_t)sizeof(raw), &raw, OBSERVER_AL_READ_TIMEOUT_US) > 0)
            {
                session->al_read_code[axis] = etohs(raw);
                session->al_read_code_read[axis] = true;
            }
        }
    }
    atomic_store_explicit(&session->al_read_completed_generation, generation,
                          memory_order_release);
    *serviced_generation = generation;
}

/* 50ms 睡眠同样要可中断，否则 join 还要多等一个完整睡眠周期。 */
static void observer_sleep(emaster_soem_session_t *session, const struct timespec *interval)
{
    const struct timespec slice = {0, 1000000}; /* 1ms */
    struct timespec remaining = *interval;

    while (session->observer_running && (remaining.tv_sec > 0 || remaining.tv_nsec > 0))
    {
        /* 相位逐片登记：睡眠片的起点是反推"标志落下时线程是否在睡"的依据，
         * 也说明 join 最多还要等这一个片（1ms）而不是整个 50ms。 */
        observer_enter_phase(session, EMASTER_OBSERVER_PHASE_SLEEP);
        if (nanosleep(&slice, NULL) != 0)
        {
            return;
        }
        if (remaining.tv_nsec >= slice.tv_nsec)
        {
            remaining.tv_nsec -= slice.tv_nsec;
        }
        else
        {
            if (remaining.tv_sec == 0)
            {
                return;
            }
            remaining.tv_sec -= 1;
            remaining.tv_nsec += 1000000000L - slice.tv_nsec;
        }
    }
    if (!session->observer_running)
    {
        observer_note_stop(session, EMASTER_OBSERVER_STOP_SITE_SLEEP);
    }
}

static void *observer_thread_func(void *arg)
{
    emaster_soem_session_t *session = (emaster_soem_session_t *)arg;
    struct timespec interval = {0, 50000000}; /* 50ms */
    uint64_t iteration = 0U;
    uint32_t sdo_serviced_generation = 0U;
    uint32_t al_serviced_generation = 0U;
    emaster_observer_stop_trace_t *trace = &session->report->observer_stop;

    /*
     * 按设计本条线程是"非 RT"（本文件顶部第一行就写着），但 pthread_create 会从
     * 主线程继承 SCHED_FIFO 与优先级，不显式退一次就名不副实：它会与周期线程同核
     * 同级别，两边互不抢占。理由与内核实测见 emaster/thread_sched.h。
     */
    (void)emaster_thread_leave_realtime("观测线程");

    /*
     * 常开路径只留一行。原先启动五行、每轴头三次读取的明细、每 20 轮一条的汇总
     * 都直接写 stderr，一次 424 s 的运行光是这些就是 1.4 MB。明细挪到
     * EMASTER_OBSERVER_VERBOSE 后面（默认关），要查通道通不通的时候再打开。
     *
     * 常开保留的只剩真正一次性的事件：本条启动、下面的 CiA402 错误码警告、
     * 1C32/1C33 首次非零、退出。它们每次运行最多各出一次。
     */
    bool verbose = emaster_soem_env_flag_enabled("EMASTER_OBSERVER_VERBOSE");

    if (session->plan == NULL)
    {
        fprintf(stderr, "[P4.3] 错误：session->plan 为 NULL，线程退出\n");
        return NULL;
    }

    fprintf(stderr, "[P4.3] SDO 观测线程已启动：轴数=%zu 明细=%s\n",
            session->plan->axis_count, verbose ? "on" : "off");
    fflush(stderr);

    /*
     * 本轮快照的累积区。**只属于本线程**，跨轮保留：没读到的字段保持上一轮的值，
     * 与旧实现里"读失败就留着 session->axes[] 里的旧值"逐字等价。每轮轴循环结束后
     * 整体发布一次，消费者因此天然拿到"所有轴同源"的一批值。
     */
    emaster_observation_slow_state_t slow_state;

    memset(&slow_state, 0, sizeof(slow_state));

    for (;;)
    {
        uint64_t iteration_start_ns;
        uint64_t iteration_ns;

        /*
         * 先服务未决的首次不符补读，**再**判停止。
         *
         * 顺序是判据的一部分：主站中止时会先清 observer_running、再 join，若把停止检查
         * 放在前面，这个标志就永远等不到消费者——2026-10-12 第一轮 12 轴全是 al_read=false
         * 正是这么丢的。补读自己带预算，所以放在停止检查之前不会让 join 变成无界等待。
         */
        observer_service_first_mismatch(session);

        /* 命令口的单次 SDO 读。放在停止检查之前，理由与补读相同：停机途中也要
         * 给等待方一个明确结果，而不是让它等一个永远不会来的完成代次。 */
        observer_service_sdo_request(session, &sdo_serviced_generation);
        /* 命令口的 AL 状态读。与 SDO 同一个理由放在停止检查之前：即使线程马上要
         * 退出，等待方也要拿到一个明确的完成代次。 */
        observer_service_al_request(session, &al_serviced_generation);
        /* 收包打点：出错时把最近 64 拍的 (交换号, 收包耗时, WKC) 打到 stderr。 */
        if (session->wkc_trace_dump) {
            session->wkc_trace_dump = false;
            fprintf(stderr, "[WKC-TRACE] 最近 64 拍：exchange receive_us wkc\n");
            for (size_t offset = 0U; offset < 64U; ++offset) {
                const size_t index = (session->wkc_trace_head + offset) % 64U;
                if (session->wkc_trace[index].exchange == 0U) {
                    continue;
                }
                fprintf(stderr, "[WKC-TRACE] %llu %u %d\n",
                        (unsigned long long)session->wkc_trace[index].exchange,
                        (unsigned)session->wkc_trace[index].receive_us,
                        (int)session->wkc_trace[index].wkc);
            }
        }

        if (!session->observer_running)
        {
            /* 循环顶发现：睡眠片与读入口都没先看到它，说明标志落在两次检查之间。 */
            observer_note_stop(session, EMASTER_OBSERVER_STOP_SITE_BETWEEN);
            break;
        }

        iteration_start_ns = observer_now_ns();
        /*
         * 同步诊断探针只在驱动器已经在 OP 里之后才读：进入 OP 之前 DC 同步还没跑，
         * 1C32/1C33 的计数器没有意义，先读一次会把启动瞬态记成运行期事件。
         */
        const bool probe_sync = (iteration % OBSERVER_SYNC_PROBE_INTERVAL) == 0U &&
                                session->report->op_reached;

        for (size_t axis = 0U; axis < session->plan->axis_count; ++axis)
        {
            trace->current_axis = axis;
            /*
             * 遥测清单来自设备配置：通用代码只按声明读，不写死供应商对象号。
             * 缓存保存本轮读数，供打印与写样本两段共用；上界只约束仪表读数的规模，
             * 超出上界的条目按"本轮未读"处理，字段保持上一轮的值，与读失败同义。
             */
            const emaster_slave_profile_t *device_profile =
                session->plan->axes[axis].device_profile;
            const emaster_slow_telemetry_t *telemetry =
                device_profile == NULL ? NULL : device_profile->slow_telemetry;
            size_t telemetry_count =
                device_profile == NULL ? 0U : device_profile->slow_telemetry_count;
            int telemetry_wkc[OBSERVER_TELEMETRY_CACHE_MAX];
            int64_t telemetry_value[OBSERVER_TELEMETRY_CACHE_MAX];
            uint16_t slave_position = emaster_soem_session_axis_slave(session, axis);

            if (telemetry_count > OBSERVER_TELEMETRY_CACHE_MAX)
            {
                telemetry_count = OBSERVER_TELEMETRY_CACHE_MAX;
            }
            /*
             * 快照里这一轴的位置。轴数超过快照上限时本轮不写样本——多出来的轴在
             * 观测通道与报告里本来就不存在（环形缓冲同样按 16 轴截断），这里不假装
             * 有，但也绝不让索引越界。
             */
            emaster_observation_slow_axis_t *slot =
                axis < (size_t)EMASTER_OBSERVATION_MAX_AXES ? &slow_state.axes[axis] : NULL;
            bool axis_valid = false;

            memset(telemetry_wkc, 0, sizeof(telemetry_wkc));
            memset(telemetry_value, 0, sizeof(telemetry_value));

            /* 按清单逐条读取；读到的原始字节按声明宽度解码。 */
            for (size_t entry_index = 0U; entry_index < telemetry_count; ++entry_index)
            {
                const emaster_slow_telemetry_t *entry = &telemetry[entry_index];
                uint8_t buffer[4] = {0U, 0U, 0U, 0U};
                int size = observer_telemetry_width(entry->type);

                if (!observer_telemetry_is_observed(entry->semantic) || size <= 0)
                {
                    continue;
                }
                telemetry_wkc[entry_index] = observer_sdo_read(
                    session, slave_position, entry->index, entry->subindex, &size, buffer);
                telemetry_value[entry_index] = observer_decode_telemetry(buffer, entry->type);
            }

            /* 前 3 次读取的逐字段明细，只在 verbose 下打印。计数用轮次而不是逐轴计数：
             * 一轴一轮只读一次，两者本是同一个数，而轮次不需要每轴一份额外状态。 */
            if (verbose && iteration < 3U)
            {
                fprintf(stderr, "[P4.3] 轴%zu 第%lu次读取:\n", axis,
                        (unsigned long)(iteration + 1U));
                for (size_t entry_index = 0U; entry_index < telemetry_count; ++entry_index)
                {
                    if (!observer_telemetry_is_observed(telemetry[entry_index].semantic))
                    {
                        continue;
                    }
                    observer_print_telemetry_entry(stderr, &telemetry[entry_index],
                                                   telemetry_wkc[entry_index],
                                                   telemetry_value[entry_index]);
                }
            }

            /*
             * 相位：解算并写样本。原先每 20 次读取有一条 stderr 日志落在这里，而
             * stderr 是无缓冲的——这一轮里最可能被 I/O 挡住的就是这一段（现在这类
             * 日志只在 EMASTER_OBSERVER_VERBOSE 下才有，但保留这段说明：它解释了
             * 为什么本线程私有的数据也不该在锁里写）。
             */
            observer_enter_phase(session, EMASTER_OBSERVER_PHASE_SAMPLE);
            /*
             * 写本轮快照。**不取锁**：这份 slow_state 是本线程私有的，发布时才有
             * 别的线程看得见，而发布走的是 seqlock（写者只做两次序号存 + 一次屏障）。
             * 原先这里取 observer_mutex，而周期线程每拍也取它——那把锁没有继承优先级，
             * 持锁方又是本线程（会在锁内做 fprintf），周期线程等它就成了一段无界等待。
             */
            for (size_t entry_index = 0U; entry_index < telemetry_count; ++entry_index)
            {
                if (slot == NULL)
                {
                    break;
                }
                observer_store_telemetry(slot, &telemetry[entry_index],
                                         telemetry_wkc[entry_index],
                                         telemetry_value[entry_index], &axis_valid);
                if (telemetry_wkc[entry_index] > 0 &&
                    iteration < 3U &&
                    telemetry[entry_index].semantic == EMASTER_TELEMETRY_ERROR_CODE &&
                    telemetry_value[entry_index] != 0)
                {
                    fprintf(stderr, "[P2.6] 警告：轴%zu 检测到 CiA402 错误码 0x%04X\n", axis,
                            (unsigned)(uint16_t)telemetry_value[entry_index]);
                }
            }
            if (slot != NULL)
            {
                slot->valid = axis_valid;
                /*
                 * 读到的时刻只在真读到时打，而且**跨轮保留**（slow_state 只在启动时
                 * 归零一次）：它回答的是"最后一次读到这一轴是什么时候"，与 valid 回答
                 * 的"本轮读没读到"是两件事。停机信号截断的是最后一轮，而报告要的恰恰
                 * 是前者——没有它，报告只能拿 valid 当"有没有值"用，于是"上一轮读到的
                 * 42.0 °C"被印成 0（P11.8）。
                 */
                if (axis_valid)
                {
                    slot->last_read_ns = observer_now_ns();
                }
            }

            /* 每 20 轮一条的汇总（约 1 秒间隔），只在 verbose 下打印。 */
            if (verbose && iteration % 20U == 0U)
            {
                bool first_field = true;

                fprintf(stderr, "[P4.3] 轴%zu:", axis);
                for (size_t entry_index = 0U; entry_index < telemetry_count; ++entry_index)
                {
                    if (!observer_telemetry_is_observed(telemetry[entry_index].semantic))
                    {
                        continue;
                    }
                    fprintf(stderr, "%s", first_field ? " " : ", ");
                    first_field = false;
                    observer_print_telemetry_value(stderr, &telemetry[entry_index],
                                                   telemetry_value[entry_index]);
                }
                fprintf(stderr, " (读取次数=%lu)\n", (unsigned long)(iteration + 1U));
            }

            if (probe_sync)
            {
                observer_sync_probe_t sm2_probe;
                observer_sync_probe_t sm3_probe;
                /*
                 * session->exchange 由周期线程每毫秒推进，这里只作为诊断读数的时间坐标；
                 * 对齐的 64 位读不会读到半截数值，最多读到相邻的交换号，
                 * 差一个周期不影响"这次丢失发生在运行期还是停机瞬间"的判断。
                 */
                uint64_t exchange_now = session->exchange;
                bool first_sm2 = false;
                bool first_sm3 = false;

                memset(&sm2_probe, 0, sizeof(sm2_probe));
                memset(&sm3_probe, 0, sizeof(sm3_probe));
                bool sm2_ok = observer_read_sync_counters(session, slave_position,
                                                          UINT16_C(0x1C32), &sm2_probe);
                bool sm3_ok = observer_read_sync_counters(session, slave_position,
                                                          UINT16_C(0x1C33), &sm3_probe);
                /* 两次读数之后不是读，是算：相位从这里退回 SAMPLE，别把上一拍的读当现场。 */
                observer_enter_phase(session, EMASTER_OBSERVER_PHASE_SAMPLE);

                /*
                 * 不取锁。这一族字段（sm2_/sm3_/sm_sync_probe_count）只有本线程写、
                 * 只有停机后序列化报告时读，而报告落盘发生在 join 之后——写者的
                 * 全部写对读者可见靠的是 pthread_join 建立的 happens-before，
                 * 不需要另外的同步。原先那把锁在这里也保护不到什么：周期线程从来
                 * 没读过它们。
                 *
                 * 计数的是"这一轴成功读到过同步计数的轮数"（1C32/1C33 任一成功即可），
                 * 用来说明 first_error_exchange=0 确实是"全程读到非零之前都没事"，
                 * 而不是"探针一次都没读成功"。
                 */
                if (sm2_ok || sm3_ok)
                {
                    ++session->axes[axis].sm_sync_probe_count;
                }
                if (sm2_ok)
                {
                    first_sm2 = observer_record_sync_probe(
                        &session->axes[axis].sm2_first_error_exchange,
                        &session->axes[axis].sm2_first_error_missed,
                        &session->axes[axis].sm2_first_error_sync_error,
                        &session->axes[axis].sm2_last_missed,
                        &session->axes[axis].sm2_last_sync_error, &sm2_probe, exchange_now);
                }
                if (sm3_ok)
                {
                    first_sm3 = observer_record_sync_probe(
                        &session->axes[axis].sm3_first_error_exchange,
                        &session->axes[axis].sm3_first_error_missed,
                        &session->axes[axis].sm3_first_error_sync_error,
                        &session->axes[axis].sm3_last_missed,
                        &session->axes[axis].sm3_last_sync_error, &sm3_probe, exchange_now);
                }

                /* 首次非零只在日志里报一次，不必等几百 MB 的报告落地才能看到时刻。 */
                if (first_sm2)
                {
                    fprintf(stderr, "[P4.3] 轴%zu 运行期首次读到 1C32 非零：交换号=%" PRIu64
                                    " missed=%u sync_error=%d\n",
                            axis, exchange_now, (unsigned int)sm2_probe.sm_event_missed,
                            sm2_probe.sync_error ? 1 : 0);
                }
                if (first_sm3)
                {
                    fprintf(stderr, "[P4.3] 轴%zu 运行期首次读到 1C33 非零：交换号=%" PRIu64
                                    " missed=%u sync_error=%d\n",
                            axis, exchange_now, (unsigned int)sm3_probe.sm_event_missed,
                            sm3_probe.sync_error ? 1 : 0);
                }
            }
        }

        ++iteration;
        trace->iteration_count = iteration;
        /*
         * 一轮结束才发布，且只发布一次。
         *
         * 发布粒度是"轮"而不是"轴"：一批慢速量要么整批换新，要么整批不动，消费者
         * 因此不会拿到"轴1是本轮的、轴2是上一轮的"这种拼出来的状态。轴上时间偏差
         * 本来就有（一轮里逐轴串行读），这个粒度如实保留了它，而不是假装没有。
         *
         * 放在睡眠之前：这一轮读到的值立刻可见，不用等 50 ms 的睡眠走完。
         */
        slow_state.cycle = session->exchange;
        slow_state.monotonic_ns = observer_now_ns();
        slow_state.axis_count = session->plan->axis_count > (size_t)EMASTER_OBSERVATION_MAX_AXES
                                    ? (uint32_t)EMASTER_OBSERVATION_MAX_AXES
                                    : (uint32_t)session->plan->axis_count;
        slow_state.read_count = (uint32_t)(iteration & UINT64_C(0xFFFFFFFF));
        emaster_observation_slow_publish(&session->observation_slow, &slow_state);
        {
            /* 单轮工作耗时（不含睡眠）：50 ms 周期里真正占核的部分，也是"同优先级 FIFO
             * 线程互相遮挡"时最该被看见的量。 */
            uint64_t iteration_end_ns = observer_now_ns();

            iteration_ns = iteration_end_ns > iteration_start_ns
                               ? iteration_end_ns - iteration_start_ns
                               : 0U;
            if (iteration_ns > trace->iteration_max_ns)
            {
                trace->iteration_max_ns = iteration_ns;
            }
        }
        observer_sleep(session, &interval);
    }
    trace->loop_exit_ns = observer_now_ns();

    fprintf(stderr, "[P4.3] SDO 观测线程已退出\n");
    /*
     * 收尾时刻单独记：这条 fprintf 走的是无缓冲 stderr，主线程在 join 里等它写完。
     * "看见标志 → 循环退出"与"循环退出 → 线程函数返回"两段分开，才能判断 join 的
     * 双峰是等待检查点还是被收尾的 I/O 挡住。
     */
    trace->exit_ns = observer_now_ns();
    /*
     * 线程函数里的最后一件事。放在 return 之前而不是循环出口：调用者看到的必须是
     * "这个线程已经没事可做了"，而不是"它刚决定要退"。之后真正回收仍然靠 pthread_join，
     * 这个标志只负责让停机序言不必在 join 上阻塞掉一段过程数据。
     */
    session->observer_exited = true;
    return NULL;
}

bool emaster_soem_session_start_observer(emaster_soem_session_t *session)
{
    /*
     * 快照必须在任何线程碰它之前归零。放在这里而不是会话初始化处：本函数是观测
     * 线程的唯一入口，归零与"线程从此可能发布"挨着，读者不会读到未初始化的序号。
     */
    emaster_observation_slow_init(&session->observation_slow);

    session->observer_running = true;

    /*
     * 栈尺寸必须显式给，理由与实测见 OBSERVER_THREAD_STACK_BYTES 处的注释：默认
     * 8 MB 在 mlockall(MCL_FUTURE) 下的首次锁页要 258–872 µs，而这一段正好在受
     * 周期时钟管的交接片里，会把开局那一拍顶过栅格点。
     *
     * 属性初始化失败不中止：退回 NULL（默认属性）至少线程还能起来，代价只是那一片
     * 恢复成几百微秒——比整个会话起不来轻。
     */
    {
        pthread_attr_t attr;
        const bool attr_ready = pthread_attr_init(&attr) == 0;

        if (attr_ready)
        {
            (void)pthread_attr_setstacksize(&attr, (size_t)OBSERVER_THREAD_STACK_BYTES);
        }
        const int create_rc = pthread_create(&session->observer_thread,
                                            attr_ready ? &attr : NULL,
                                            observer_thread_func, session);
        if (attr_ready)
        {
            (void)pthread_attr_destroy(&attr);
        }
        if (create_rc != 0)
        {
            session->observer_running = false;
            return false;
        }
    }

    session->observer_thread_created = true;
    return true;
}

/*
 * 停机拆成三段（EMASTER_SHUTDOWN_INLINE_PROLOGUE 的停机序言要用）：
 *
 *   request  ── 置标志。不阻塞，调用者可以立刻回去发下一帧。
 *   exited   ── 只看一眼线程有没有跑完，不阻塞、不回收。
 *   reap     ── pthread_join + 销毁互斥锁。只有在 exited 为真之后调用才不阻塞。
 *
 * 之所以必须拆开：join 会一直等到观测线程把手上的邮箱读做完（实测最长 5.34 ms），
 * 而这段等待原先整个落在"周期已停、停机帧未发"的窗口里，经时钟栅格量化成 2～3 ms
 * 的过程数据断供，驱动器按 CiA402 同步容差直接掉出 OP。拆开后这三段可以分散到
 * 不同的周期里，中间照常发帧，等待就不再等于断供。
 *
 * stop_observer = request + reap，语义与拆分之前逐字一致。
 */
void emaster_soem_session_request_observer_stop(emaster_soem_session_t *session)
{
    if (session == NULL || !session->observer_thread_created)
    {
        return;
    }

    /*
     * 先记时刻再置标志，次序不能反：这两个时间点之间的差就是"标志落下 → 被看见"，
     * 而 join 的总耗时是双峰的（12 臂实测 ≤0.806 ms 全通过、≥0.935 ms 全失败）。
     * 不把这两段分开，就只能看到"join 长了一点"，看不出长在哪。
     */
    session->observer_exited = false;
    session->report->observer_stop.stop_flag_ns = observer_now_ns();
    session->observer_running = false;
}

bool emaster_soem_session_observer_exited(const emaster_soem_session_t *session)
{
    /* 没起来过的线程算已经退出：调用者据此直接进 next 步，不会白等。 */
    return session == NULL || !session->observer_thread_created || session->observer_exited;
}

void emaster_soem_session_reap_observer(emaster_soem_session_t *session)
{
    if (session == NULL || !session->observer_thread_created)
    {
        return;
    }

    pthread_join(session->observer_thread, NULL);
    /*
     * join 之后的**唯一**回填点：报告序列化读的是 session->axes[]，而慢速量现在住在
     * 快照里，这一步是两者之间唯一的桥。放这里而不是别处，是因为它恰好就是"观测线程
     * 已经不再写任何东西"的那一点——读者要的是 join 建立的 happens-before，早一步
     * 就没有了。
     */
    emaster_soem_session_observation_flush_slow(session);
    session->observer_thread_created = false;
}

void emaster_soem_session_stop_observer(emaster_soem_session_t *session)
{
    if (session == NULL || !session->observer_thread_created)
    {
        return;
    }

    emaster_soem_session_request_observer_stop(session);
    emaster_soem_session_reap_observer(session);
}
