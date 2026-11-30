#include "session_internal.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * WKC 错误恢复由配置策略决定，不再硬编码阈值。
 * 配置策略在 config/error_recovery_policies/ 中定义，部署配置引用具体策略。
 */

/*
 * 错误计数器读取（每从站一次 FPRD(0x0300)）的采样间隔。它是诊断，不是控制：
 * 实测 p50 149 µs（1 ms 周期的 15%），总线异常时三次全部超时、最坏 808 µs。
 * 也就是说它恰好在最不该拖长周期的时刻最贵，而那时读也读不到——2026-09-14 的
 * 一次运行里 error_counter_read_fail_count=3 全部落在同一个故障周期上，正是这
 * 808 µs 把一次 269 µs 的收包抖动放大成当次唯一的超预算周期（约 1080 µs）。
 * 改成抽样之后，正常周期尾部只剩收包与邮箱推进。
 */
/*
 * 可在编译时覆盖，用于 A/B 实验：把间隔设成一个大到运行期内不会命中的值
 * （例如 -DEMASTER_ERROR_COUNTER_READ_INTERVAL=100000000U），就能整体关掉
 * 周期内的 FPRD(0x0300)，用来把"主站自己的诊断读"与"链路本身"分开归因。
 * 关闭后报告里 error_counter_read_attempt_count 会停在 1、skip_count 停在 0，
 * 可据此确认开关确实生效。默认值不变。
 */
#ifndef EMASTER_ERROR_COUNTER_READ_INTERVAL
#define EMASTER_ERROR_COUNTER_READ_INTERVAL 50U
#endif

/*
 * 本周期收包段超过这个时长就认为已经在承压，本次跳过错峰读取。
 * 健康运行的收包段 p50 约 50 µs，丢帧前那次先兆抬升到 50–125 µs。
 */
#define EMASTER_ERROR_COUNTER_STRESS_NS UINT64_C(150000)

/*
 * P8.2: 诊断读的每轴额度上下限（µs）。
 *
 * 上限沿用改动前的固定值：一个轴的诊断读不该比"一次正常收包"贵太多，250 µs 是
 * 原先的取值，没有理由因为轴数少就允许它更贵。
 *
 * 下限是"这个读还有没有意义"的门槛：低于 50 µs 的 FPRD 在台架上几乎必然超时
 * （健康周期的收包段 p50 就约 50 µs），读了也读不到，只是把超时预算花掉。
 * 所以低于下限不是"读得快一点"，而是这一拍不读。
 */
#define EMASTER_ERROR_COUNTER_MAX_TIMEOUT_US 250
#define EMASTER_ERROR_COUNTER_MIN_TIMEOUT_US 50

/*
 * 首次不符时那次 AL 状态广播读的超时上限。
 *
 * 为什么不是 EC_TIMEOUTRET（2000 µs）：A/B 实测（各 6 轮，只差这一件事）里，
 * 原来那次读把一次 1 ms 的丢帧放大成 3.000 ms 的帧间隔，6 轮掉 2 轮轴；
 * 跳过它之后 6 轮一次不掉，而两组的丢帧次数相同。放大器是这次读，不是链路。
 * 200 µs 是"够一次广播往返、又不吃掉周期预算"的量级：健康周期收包 p50 约 50 µs。
 */
#define EMASTER_FIRST_MISMATCH_AL_TIMEOUT_US 200

/*
 * P8.2 的额度算法，P11.3 起由周期内的诊断读与启动阶段的交接读共用。
 *
 * 从"周期长度 − 收包超时"里按轴数除出来，量不够下限就返回 0（表示不该读）。
 * 除法的代价是轴数一涨、每轴额度变小——这正是想要的：总预算不变，轴多了每轴
 * 分到的就少。除不尽的部分（余数）不利用：宁可低估预算，不可高估。
 *
 * 交接读每次只读一个轴，所以调用者拿这个每轴额度当单次超时；这不是"每个轴各读
 * 一次所以只有一次"，而是"一片只花一片的钱"——交接段整个塞进一个周期才是要避免的
 * 那件事，见 session_start.c 里的说明。
 */
uint32_t emaster_soem_session_fprd_budget_us(const emaster_soem_session_t *session,
                                             int frame_timeout_us)
{
    int cycle_us;
    int fprd_budget_us;
    int per_axis_us;

    if (session == NULL || session->plan == NULL || session->plan->axis_count == 0U)
    {
        return 0U;
    }
    cycle_us = (int)(session->plan->cycle_ns / 1000U);
    fprd_budget_us = cycle_us - frame_timeout_us;
    if (fprd_budget_us <= 0)
    {
        return 0U;
    }
    per_axis_us = fprd_budget_us / (int)session->plan->axis_count;
    if (per_axis_us > EMASTER_ERROR_COUNTER_MAX_TIMEOUT_US)
    {
        per_axis_us = EMASTER_ERROR_COUNTER_MAX_TIMEOUT_US;
    }
    if (per_axis_us < EMASTER_ERROR_COUNTER_MIN_TIMEOUT_US)
    {
        return 0U;
    }
    return (uint32_t)per_axis_us;
}

void emaster_soem_session_note_deadline_missed(emaster_soem_session_t *session)
{
    for (size_t axis = 0U; axis < session->plan->axis_count; ++axis)
    {
        emaster_cyclic_timing_stats_note_deadline_missed(&session->axes[axis].timing);
    }
}

/*
 * 按配置策略判断本次死区超时是否在可恢复范围内。
 * 若策略允许：把节拍重新钉回最近的周期边界（见 emaster_cycle_clock_recover），
 * 清除 deadline_missed，返回 true。
 * 若策略不允许或时钟重置失败：返回 false，调用者负责锁存失败。
 */
bool emaster_soem_session_try_deadline_recovery(emaster_soem_session_t *session)
{
    if (session->error_recovery_policy == NULL ||
        !session->error_recovery_policy->deadline_recovery.enabled)
    {
        return false;
    }
    if (session->clock.consecutive_deadline_misses >
        session->error_recovery_policy->deadline_recovery.consecutive_error_threshold)
    {
        return false;
    }
    return emaster_cycle_clock_recover(&session->clock);
}

/* CLOCK_MONOTONIC 转 ns；失败时不动输出，调用者据此放弃这一段计时。 */
static bool monotonic_ns(const struct timespec *stamp, uint64_t *out)
{
    if (stamp == NULL || out == NULL || stamp->tv_sec < 0 || stamp->tv_nsec < 0)
    {
        return false;
    }
    *out = (uint64_t)stamp->tv_sec * UINT64_C(1000000000) + (uint64_t)stamp->tv_nsec;
    return true;
}

/*
 * 收一拍。滚动环永远收；窗口打开后**同时**往窗口里追加，直到收满为止。
 *
 * 关窗只看条数、不看时间：窗口满了再收就要挤掉最前面的那些拍，而它们正是"异常之前"
 * 的现场，比后面补上来的更值钱。
 */
static void cycle_trace_push(emaster_cycle_trace_t *trace,
                             const emaster_cycle_trace_sample_t *sample)
{
    trace->samples[trace->write_index] = *sample;
    trace->write_index = (trace->write_index + 1U) % EMASTER_CYCLE_TRACE_CAPACITY;
    if (trace->sample_count < EMASTER_CYCLE_TRACE_CAPACITY)
    {
        ++trace->sample_count;
    }

    if (trace->window_open && trace->window_count < EMASTER_CYCLE_TRACE_WINDOW_CAPACITY)
    {
        trace->window[trace->window_count] = *sample;
        ++trace->window_count;
    }
}

/*
 * 打开异常窗口：按时间顺序把当前环里已有的拍搬进窗口的"之前"那一段，整个会话只做一次。
 *
 * 调用点在**本周期入环之前**（record_first_mismatch_scene 早于周期尾部的 push），
 * 所以这里搬进来的是不符之前的那些拍，而不符那一拍本身由紧随其后的 push 落进
 * window[trigger_index]。窗口不在这里关：后面的 push 会继续收"之后"的 POST 拍。
 */
static void cycle_trace_open_window(emaster_cycle_trace_t *trace)
{
    size_t count = trace->sample_count;
    size_t start = (trace->write_index + EMASTER_CYCLE_TRACE_CAPACITY - count) %
                   EMASTER_CYCLE_TRACE_CAPACITY;

    for (size_t index = 0U; index < count; ++index)
    {
        trace->window[index] = trace->samples[(start + index) % EMASTER_CYCLE_TRACE_CAPACITY];
    }
    trace->window_count = count;
    trace->trigger_index = count;
    trace->window_open = true;
}

/*
 * 周期时序越界的分档计数与连续段。
 *
 * 三个量的越界方向不同：发帧晚点与收包耗时是"越大越坏"，sync0 裕量是"越小越坏"。
 * 分档只在越界侧细分，正常侧一律归第 0 档——"比正常还好"没有诊断价值。
 *
 * 连续段的判据取得比第 1 档更严（发晚 25 us、收包 200 us）：10 us 级的抖动在非实时
 * 内核上常见，拿它当越界会让"最长连续段"恒等于运行的拍数，这个数就没有信息了。
 */
static void timing_excursions_record(emaster_control_session_report_t *report,
                                     int32_t send_lateness_ns,
                                     uint64_t receive_duration_ns,
                                     int32_t sync0_margin_ns,
                                     uint64_t exchange)
{
    emaster_timing_excursions_t *excursions = &report->timing_excursions;
    uint32_t bucket;

    bucket = 0U;
    if (send_lateness_ns >= 50000)      { bucket = 3U; }
    else if (send_lateness_ns >= 25000) { bucket = 2U; }
    else if (send_lateness_ns >= 10000) { bucket = 1U; }
    ++excursions->send_late_buckets[bucket];
    if (send_lateness_ns >= 25000)
    {
        ++excursions->send_late_run;
        if (excursions->send_late_run > excursions->send_late_max_consecutive)
        {
            excursions->send_late_max_consecutive = excursions->send_late_run;
            excursions->send_late_max_exchange = exchange;
        }
    }
    else
    {
        excursions->send_late_run = 0U;
    }

    bucket = 0U;
    if (receive_duration_ns >= 250000U)     { bucket = 3U; }
    else if (receive_duration_ns >= 200000U) { bucket = 2U; }
    else if (receive_duration_ns >= 150000U) { bucket = 1U; }
    ++excursions->receive_buckets[bucket];
    if (receive_duration_ns >= 200000U)
    {
        ++excursions->receive_slow_run;
        if (excursions->receive_slow_run > excursions->receive_slow_max_consecutive)
        {
            excursions->receive_slow_max_consecutive = excursions->receive_slow_run;
            excursions->receive_slow_max_exchange = exchange;
        }
    }
    else
    {
        excursions->receive_slow_run = 0U;
    }

    /* 裕量递减分档：>=150 us 归第 0 档，<50 us 归第 3 档。 */
    bucket = 0U;
    if (sync0_margin_ns < 50000)       { bucket = 3U; }
    else if (sync0_margin_ns < 100000) { bucket = 2U; }
    else if (sync0_margin_ns < 150000) { bucket = 1U; }
    ++excursions->margin_buckets[bucket];
}

/*
 * 第一个 WKC 不符当下的现场：冻结不符之前的周期现场，并读一次三轴 AL 状态。
 *
 * 2026-09-16 实测推翻了这里原先"不发邮箱就不花钱"的判断：ecx_readstate 的第一发
 * 是一个广播读，只要它不齐——刚丢过帧的网卡正是这种时候——SOEM 就退化成每从站
 * 一个数据报、每个吃 2 ms 级的 EC_TIMEOUTRET。实测这一拍的未覆盖尾部是
 * 3.296/3.401 ms（正常周期 0.17–0.22 ms），吃穿 1 ms 预算 → 周期末判超限 →
 * recover 把 deadline 前移 2 ms → 下一帧距 4.001/4.000 ms → 四轴 AL 20/0x001A
 * 掉出 OP，会话以 WKC 不符终止。也就是说仪表亲手制造了它要观测的那次掉出，
 * 而且这次是在周期里、在容错策略本来会容忍的那个单帧丢失之后。
 *
 * EMASTER_NO_FIRST_MISMATCH_AL_READ 置真则整段跳过这次读，用来把"主站自己的
 * 诊断读"与"链路本身"分开归因；跳过时报告里 first_mismatch_al_read 全为 false，
 * 可据此确认开关确实生效。默认关＝维持既有行为。
 *
 * 更直接的问法是"第一个不符那一刻，驱动器自己的 SM2 事件丢失计数是多少"：
 * 若已经接近阈值，说明驱动器先开始丢同步事件、帧异常是后果；若是 0，说明帧先出
 * 了问题。但读出这个计数只能走邮箱（1C32:11），而邮箱往返在本台架上约 2.7 ms
 * （观测线程一轮 21 次往返约 56 ms，加 50 ms 睡眠），三轴两次读约 16 ms 的过程
 * 数据静默，远超把驱动器推出 OP 所需的 6 次 SM2 事件。也就是说这个仪表会亲手
 * 制造它正在观测的那次掉出——观测线程改用 50 轮一次的低频探针，正是同一个理由。
 *
 * 因此现场只记录免费的事实：帧已经短了(WKC)，而驱动器还没有被任何停机流程碰过
 * (AL state)。因果方向由两者的先后回答；计数是否已经在涨，留给低频探针和停机
 * 后的一次性读数去回答。
 */
static void record_first_mismatch_scene(emaster_soem_session_t *session)
{
    emaster_control_session_report_t *report = session->report;

    /*
     * 只认整个会话的第一次。连续计数在任何一个"帧正常"的周期上清零，因此"某一段
     * 连续错误的第一次"可能发生很多次：实测那次运行的两次现场相差两个周期，第一次
     * 三轴都还在 OP，第二次轴 3 已经 AL 0x1A——真正有判别力的是前一份，不能覆盖。
     */
    if (report->first_mismatch_present)
    {
        return;
    }
    report->first_mismatch_present = true;
    report->first_mismatch_exchange = session->exchange;
    report->first_mismatch_wkc = report->actual_wkc;
    /*
     * 不符这一周期驱动器看到的帧距。现场环的副本记的是不符之前的 64 个周期，
     * 不含本周期，单独留一个标量才能回答"从站掉出的那一刻，总线刚断多久"。
     */
    report->first_mismatch_frame_interval_ns = session->frame_interval_ns;
    cycle_trace_open_window(&report->cycle_trace);
    report->cycle_trace.mismatch_present = true;
    report->cycle_trace.mismatch_exchange = session->exchange;
    report->cycle_trace.mismatch_wkc = report->actual_wkc;
    /*
     * 读一次从站状态（寄存器 datagram，不发邮箱）。此前的报告只有 WKC 数值，
     * 无法区分"驱动器先掉出 OP 导致 WKC 少计"和"帧本身出问题导致 WKC 少计"。
     */
    if (emaster_soem_env_flag_enabled("EMASTER_NO_FIRST_MISMATCH_AL_READ"))
    {
        /* 对照实验支路：跳过读，只留免费事实。报告里三轴 first_mismatch_al_read
         * 全为 false，是这一支确实走到的证据。 */
        printf("[WKC] 首次不符 交换号=%" PRIu64 "：AL 读取已按 EMASTER_NO_FIRST_MISMATCH_AL_READ 跳过\n",
               session->exchange);
        return;
    }
    /*
     * 这里**不调 ecx_readstate**。它在广播读凑不齐 slavecount 时会退化成每从站一次
     * FPRD、每次吃 EC_TIMEOUTRET（2000 µs），而"刚丢过帧"正是凑不齐的时候。
     *
     * 改发一次有界广播读，只走 ecx_readstate 的那条便宜路径：
     *   读齐 + 无错误位 + 全部同一状态 → 当场填逐轴字段，这一份就是"第一时刻"的现场；
     *   否则 → 置标志交给观测线程补完整读，周期这一拍不再为诊断停留。
     * 为什么不能整个挪给观测线程：本函数上面那段注释写着"真正有判别力的是前一份
     * 现场"——晚 50 ms 读到的已经是掉出之后的状态，因果就分不出来了。
     */
    {
        uint16_t brd_value = 0U;
        const int brd_wkc = ecx_BRD(&session->context.port, 0, ECT_REG_ALSTAT,
                                    (uint16_t)sizeof(brd_value), &brd_value,
                                    EMASTER_FIRST_MISMATCH_AL_TIMEOUT_US);
        const uint16_t brd_raw = etohs(brd_value);
        const uint16_t brd_state = (uint16_t)(brd_raw & UINT16_C(0x000F));
        const bool all_present = brd_wkc >= (int)session->context.slavecount;
        const bool no_error = (brd_raw & EC_STATE_ERROR) == 0U;
        const bool uniform = (brd_state == EC_STATE_INIT || brd_state == EC_STATE_PRE_OP ||
                              brd_state == EC_STATE_SAFE_OP || brd_state == EC_STATE_OPERATIONAL);

        if (all_present && no_error && uniform)
        {
            for (size_t axis = 0U; axis < session->plan->axis_count; ++axis)
            {
                emaster_control_session_axis_result_t *result = &session->axes[axis];
                result->first_mismatch_al_read = true;
                result->first_mismatch_al_state = brd_state;
                result->first_mismatch_al_status_code = 0x0000U;
            }
            printf("[WKC] 首次不符 交换号=%" PRIu64 "：广播读齐（wkc=%d），全部 AL state=%u 且无错误位\n",
                   session->exchange, brd_wkc, (unsigned int)brd_state);
        }
        else
        {
            session->first_mismatch_detail_wanted = true;
            printf("[WKC] 首次不符 交换号=%" PRIu64 "：广播读不齐（wkc=%d/%u）或状态不一致"
                   "（state=%u err=%d），逐轴详情交给观测线程\n",
                   session->exchange, brd_wkc, (unsigned int)session->context.slavecount,
                   (unsigned int)brd_state, no_error ? 0 : 1);
        }
    }
}

/* 现场样本里的时长用 32 位存储：单周期任何一段都不可能接近 4.29 s，超界即钳位。 */
static uint32_t clamp_u32(uint64_t value)
{
    return value > UINT32_MAX ? UINT32_MAX : (uint32_t)value;
}

/*
 * WKC 归因：工作计数器是整帧一个总和，无法区分哪台从站没计满。
 * 这里读每个从站自己的 ESC 计数寄存器：
 *   0x0300 无效帧计数（4 字节，逐端口/逐原因由 ESC 定义）
 *   0x0310 丢链计数（4 字节，逐端口）
 *   0x0134 AL 状态码
 * 基线在进 OP 后采一次；短帧发生时再采一次并求差，差值非零的那台就是嫌疑。
 */
static uint8_t read_slave_error_counters(emaster_soem_session_t *session, uint16_t slave,
                                        uint32_t *invalid_frames, uint32_t *lost_link,
                                        uint16_t *al_code)
{
    uint8_t mask = 0U;
    uint32_t invalid_value = 0U;
    uint32_t lost_value = 0U;
    uint16_t al_value = 0U;
    const uint16_t address = session->context.slavelist[slave].configadr;

    if (ecx_FPRD(&session->context.port, address, ECT_REG_RXERR, &invalid_value,
                 sizeof(invalid_value), EC_TIMEOUTRET) > 0) {
        *invalid_frames = etohl(invalid_value);
        mask |= 0x01U;
    }
    if (ecx_FPRD(&session->context.port, address, ECT_REG_LLCNT, &lost_value,
                 sizeof(lost_value), EC_TIMEOUTRET) > 0) {
        *lost_link = etohl(lost_value);
        mask |= 0x02U;
    }
    if (ecx_FPRD(&session->context.port, address, ECT_REG_ALSTATCODE, &al_value,
                 sizeof(al_value), EC_TIMEOUTRET) > 0) {
        *al_code = etohs(al_value);
        mask |= 0x04U;
    }
    return mask;
}

void emaster_soem_session_wkc_baseline_capture(emaster_soem_session_t *session)
{
    uint16_t slave;

    if (session->context.slavecount <= 0 || session->wkc_baseline_valid) {
        return;
    }
    for (slave = 1U; slave <= (uint16_t)session->context.slavecount && slave <= 16U; ++slave) {
        uint32_t invalid_value = 0U;
        uint32_t lost_value = 0U;
        uint16_t al_value = 0U;

        (void)read_slave_error_counters(session, slave, &invalid_value, &lost_value, &al_value);
        session->wkc_baseline_invalid[slave - 1U] = invalid_value;
        session->wkc_baseline_lost_link[slave - 1U] = lost_value;
        session->wkc_baseline_al_code[slave - 1U] = al_value;
    }
    session->wkc_baseline_valid = true;
}

/*
 * 停机后调用（实时线程已停、观测线程已 join）：读各从站错误计数并与基线相减。
 *
 * 为什么在这里做：错误发生时读寄存器会把实时线程推进内核 RT 限流并导致崩溃；
 * 会话结束时全机单线程，读 12 个寄存器没有任何并发风险。
 * 语义：给的是"本会话期间各从站计数器的增量"，不是"某一次错误的现场"。
 */
void emaster_soem_session_wkc_attribution_finalize(emaster_soem_session_t *session)
{
    uint16_t slave;
    uint8_t count = 0U;

    if (!session->wkc_baseline_valid || session->context.slavecount <= 0) {
        return;
    }
    for (slave = 1U; slave <= (uint16_t)session->context.slavecount && slave <= 16U; ++slave) {
        uint32_t invalid_value = 0U;
        uint32_t lost_value = 0U;
        uint16_t al_value = 0U;
        const uint8_t mask =
            read_slave_error_counters(session, slave, &invalid_value, &lost_value, &al_value);

        session->report->wkc_attribution[count].slave_position = slave;
        session->report->wkc_attribution[count].read_mask = mask;
        session->report->wkc_attribution[count].al_status_code = al_value;
        session->report->wkc_attribution[count].invalid_frame_total = invalid_value;
        session->report->wkc_attribution[count].lost_link_total = lost_value;
        session->report->wkc_attribution[count].invalid_frame_delta =
            invalid_value - session->wkc_baseline_invalid[slave - 1U];
        session->report->wkc_attribution[count].lost_link_delta =
            lost_value - session->wkc_baseline_lost_link[slave - 1U];
        ++count;
    }
    session->report->wkc_attribution_count = count;
    session->report->wkc_attribution_taken = true;
}

static emaster_control_session_status_t fail_exchange(emaster_soem_session_t *session,
                                                      emaster_audit_phase_t phase,
                                                      emaster_control_session_status_t status,
                                                      bool wkc_available) {
    emaster_cycle_failure_t *failure = &session->report->first_cycle_failure;

    if (!failure->present) {
        failure->present = true;
        failure->status = status;
        failure->phase = phase;
        failure->exchange = session->exchange;
        failure->wkc_available = wkc_available;
        failure->wkc = session->report->actual_wkc;
        failure->dc_time_ns = session->context.DCtime;
    }
    return status;
}

emaster_control_session_status_t emaster_soem_session_exchange(emaster_soem_session_t *session,
                                                               emaster_audit_phase_t phase) {
    bool matched;
    uint64_t deadline_ns;
    uint64_t now_ns;
    uint64_t next_deadline_ns;
    struct timespec send_start;
    struct timespec send_end;
    struct timespec receive_done;
    struct timespec mailbox_done;
    struct timespec receive_end;
    uint64_t receive_done_ns;
    uint64_t mailbox_done_ns;
    uint64_t receive_end_ns;
    emaster_cycle_trace_sample_t trace_sample;
    emaster_cyclic_timing_observation_t timing;
    bool tail_timing_valid;
    bool error_counter_read_failed = false;
    /*
     * 本拍 WKC 不符时按策略算出的判定，只在 !matched 时有意义。
     * 判定在初段（不符分类、现场抓取）算一次，尾部门禁复用同一个结果：两处各判一次
     * 不仅会把同一个错误记进滑动窗口两遍，还会让两处的语义各自漂移——尾部那一份
     * 此前用的是两类混合的会话累计量，既没有整帧缺失的分类，也没有窗口。
     */
    bool wkc_threshold_exceeded = false;

    if (!emaster_cycle_clock_wait(&session->clock)) {
        session->report->cycle_deadline_missed |= session->clock.deadline_missed;
        if (session->clock.deadline_missed)
        {
            emaster_soem_session_note_deadline_missed(session);
            if (session->report->first_deadline_missed_exchange == 0U)
            {
                /* 此处早于 ++exchange，本次超限对应的周期号是 exchange + 1。 */
                session->report->first_deadline_missed_exchange = session->exchange + 1U;
            }
            if (emaster_soem_session_try_deadline_recovery(session))
            {
                /* 连续超次数在阈值内，重新对齐 deadline，跳过本周期交换继续运行。 */
                return EMASTER_CONTROL_SESSION_OK;
            }
            emaster_soem_session_latch_failure(
                session, EMASTER_CONTROL_SESSION_CYCLE_DEADLINE_MISSED);
        }
        return fail_exchange(session, phase,
                             session->clock.deadline_missed
                                 ? EMASTER_CONTROL_SESSION_CYCLE_DEADLINE_MISSED
                                 : EMASTER_CONTROL_SESSION_CYCLE_WAIT_FAILED,
                             false);
    }
    /* 唤醒后立即发送。审计不再位于定时点与发包之间，输出值在下一次编码前不变。 */
    if (!emaster_cycle_clock_deadline_ns(&session->clock, &deadline_ns) ||
        clock_gettime(CLOCK_MONOTONIC, &send_start) != 0)
    {
        return fail_exchange(session, phase, EMASTER_CONTROL_SESSION_CYCLE_WAIT_FAILED, false);
    }

    /*
     * 两个超时，此前共用一个值，必须拆开。
     *
     * 过程数据收包（frame_timeout_us）是"帧回来了没有"的判据，取小了会把"回得晚"
     * 误判成"没回来"。诊断读（fprd_timeout_us）不参与这个判定，它只花预算。
     * 拆开之后两者的取值规则也分开：收包超时固定 cycle_ns/4（理由见下），
     * 诊断读的额度从"周期减去收包超时"的剩余预算里除出来。
     *
     * P8.2 之前诊断读的每轴额度等于收包超时（都是 cycle_ns/4 = 250 µs），
     * 于是全失败的最坏情况是 轴数 × 250 µs：五轴 1250 µs 已经超过 1 ms 的周期，
     * 轴数再涨只会更糟。抽样 + 承压跳过把它从"每周期"降成"偶尔一次"，但最坏
     * 情况本身没管——一个刚好落在采样点上的故障周期照样会被它拖爆。
     */
    const int cycle_us = (int)(session->plan->cycle_ns / 1000U);

    /*
     * 过程数据收包超时：固定 cycle_ns/4，运行期不随任何测量变化。
     *
     * 取值的来由是"单次失败最多占 1/4 周期预算"——帧真丢时只赔掉 1/4 周期，
     * 剩下的预算留给 recovery 追回相位。这是**故障侧的预算**，与"正常时够不够
     * 等"是两回事，所以它由周期长度决定，不由回程分布决定。
     *
     * 它确实偏紧：2026-09-16 五轴 8 臂 × 45 s 量到干净臂的收包段上限 178–222 µs，
     * 余量只有 12%；2026-09-17 再跑 5 臂（含一次 45 s 冒烟），成功回程的上限是
     * 170 / 173 / 181 / 311 / 390 µs。也就是说 250 µs 以上的成功回程真实存在，
     * **`wkc_no_frame_count` 里含一个已知的误报成分**：那些帧回来了，只是回得比
     * 超时晚。判读该计数时必须知道这一点。
     *
     * 曾经改由实测上限 × 2 导出（提交 aafff14），2026-09-17 撤回。原因是那个写法
     * 把判据变成了不可证伪的：上限是全程最大值、只涨不落，超时又等于它的 2 倍，
     * 于是一个大样本就把超时顶上去，之后的慢帧全被判成"回来了"——未回计数被它
     * 自己压成 0。5 臂实测正是如此（全 0），其中 2 臂还撞死在 cycle_ns/2 上界。
     * 放松尺度再宣布"零超时"，这个数字就不再是证据。
     *
     * 收手的判断依据：掉线的主因已另行定位并修好（停机序言，见
     * session_shutdown.c），这些未回事件从未引发过掉线；继续追这条肥尾收益不大。
     * 肥尾本身按"非 PREEMPT_RT 内核 + 台架共存负载的固有属性"记录，不再试图
     * 用超时把它盖掉。
     *
     * 保留 tail_max_receive_ok_ns / tail_max_receive_ns 的测量与上报：超时不动了，
     * 但"实测上限离超时还有多远"仍要能从报告里读出来。见下面收包段标定处。
     */
    int frame_timeout_us = cycle_us / 4;
    if (frame_timeout_us < 50)  { frame_timeout_us = 50;  }
    if (frame_timeout_us > 500) { frame_timeout_us = 500; }
    session->report->frame_timeout_us = (uint32_t)frame_timeout_us;
    /*
     * 覆盖超时，只作诊断用（标定旋钮坏了或要复现旧行为时）。给定时绕过全部钳位，
     * 否则"把超时调到 600 µs 看未回归零"这类判别实验做不了。
     */
    {
        const char *timeout_override = getenv("EMASTER_FRAME_TIMEOUT_US");

        if (timeout_override != NULL && timeout_override[0] != '\0') {
            int parsed = atoi(timeout_override);

            if (parsed >= 50) {
                frame_timeout_us = parsed;
                session->report->frame_timeout_us = (uint32_t)frame_timeout_us;
            }
        }
    }

    /*
     * P8.2: 诊断读的每轴额度见 emaster_soem_session_fprd_budget_us 的说明。
     * 额度为 0 时不再"每轴读短一点"，而是整块不读：读不到的概率高，而且真的每轴
     * 都超时会正好把剩余预算全部花光，把一个诊断读变成超过周期的阻塞。跳过是可控
     * 的损失（少一组计数器样本），拖爆周期不是。
     *
     * 位置必须在覆盖之后：上面那个覆盖是判别实验用的（"把超时调到 600 µs 看未回
     * 归零"），额度要跟着它走，否则实验测的就不是实际会发生的预算。放在覆盖之前
     * 算，算出来的额度与真正用的收包超时对不上，这个账就是假的。
     */
    int fprd_timeout_us = (int)emaster_soem_session_fprd_budget_us(session, frame_timeout_us);
    /*
     * 最坏阻塞时长，直接进报告。它由构造保证 ≤ 一个周期（额度就是从剩余预算里
     * 除出来的），所以这个字段的用途不是"发现问题"，是让读者不必重算就能核对
     * 这件事——最坏情况 ≤ 周期的证明要在报告里查得到，不能只活在注释里。
     *
     * 额度为 0（本拍不读）时只算收包那一份：此时尾部没有诊断读的阻塞。
     * 邮箱推进段不进这个账，理由见下面调用点。
     */
    session->report->tail_blocking_budget_ns =
        ((uint64_t)frame_timeout_us +
         (uint64_t)fprd_timeout_us * (uint64_t)session->plan->axis_count) * UINT64_C(1000);
    session->report->error_counter_timeout_us = (uint32_t)fprd_timeout_us;

    ++session->exchange;
    (void)ecx_send_processdata(&session->context);
    if (clock_gettime(CLOCK_MONOTONIC, &send_end) != 0)
    {
        return fail_exchange(session, phase, EMASTER_CONTROL_SESSION_CYCLE_WAIT_FAILED, false);
    }
    /*
     * 帧距仪表：驱动器判的是"两帧之间隔了多久"，不是"主站一个周期里花了多久"。
     * over_budget_cycle_count 量的是后者，而恢复路径 emaster_cycle_clock_recover
     * 整周期跳发时，主站内部分段计时全都正常，只有这个间隔会露出来。
     *
     * 缺口阈值取 1.5 个周期而不是 1 个：DC 相位修正让正常帧距在周期值上下抖动，
     * 按 1 个周期判会把约一半的正常周期误记成缺口；整周期跳发是翻倍到约 2 个周期，
     * 1.5 能干净分开。max 不设阈值，直接取运行期极值。
     */
    {
        uint64_t send_end_ns =
            (uint64_t)send_end.tv_sec * UINT64_C(1000000000) + (uint64_t)send_end.tv_nsec;
        if (session->last_send_end_valid)
        {
            uint64_t interval_ns = send_end_ns - session->last_send_end_ns;
            uint64_t gap_threshold_ns = (uint64_t)session->plan->cycle_ns +
                                        (uint64_t)session->plan->cycle_ns / 2U;

            session->frame_interval_ns = interval_ns;
            if (interval_ns > session->report->frame_interval_max_ns)
            {
                session->report->frame_interval_max_ns = interval_ns;
                session->report->frame_interval_max_exchange = session->exchange;
            }
            if (interval_ns > gap_threshold_ns)
            {
                if (session->report->frame_interval_gap_count != UINT64_MAX)
                {
                    ++session->report->frame_interval_gap_count;
                }
                if (session->report->first_frame_interval_gap_exchange == 0U)
                {
                    session->report->first_frame_interval_gap_exchange = session->exchange;
                }
            }
        }
        session->last_send_end_ns = send_end_ns;
        session->last_send_end_valid = true;
    }
    {
        /* 收包计时：只取两次单调时钟，不写 I/O。 */
        struct timespec receive_call_start;
        struct timespec receive_call_end;
        uint64_t receive_call_us = 0U;

        (void)clock_gettime(CLOCK_MONOTONIC, &receive_call_start);
        session->report->actual_wkc =
            ecx_receive_processdata(&session->context, frame_timeout_us);
        (void)clock_gettime(CLOCK_MONOTONIC, &receive_call_end);
        {
            const uint64_t start_ns = (uint64_t)receive_call_start.tv_sec * UINT64_C(1000000000) +
                                      (uint64_t)receive_call_start.tv_nsec;
            const uint64_t end_ns = (uint64_t)receive_call_end.tv_sec * UINT64_C(1000000000) +
                                    (uint64_t)receive_call_end.tv_nsec;
            receive_call_us = (end_ns - start_ns) / 1000U;
        }
        session->wkc_trace[session->wkc_trace_head].exchange = session->exchange;
        session->wkc_trace[session->wkc_trace_head].receive_us = (uint32_t)receive_call_us;
        session->wkc_trace[session->wkc_trace_head].wkc = session->report->actual_wkc;
        session->wkc_trace_head = (uint8_t)((session->wkc_trace_head + 1U) % 64U);
    }
    /*
     * 故障注入：把指定交换号伪装成"整帧未回"。默认 0、不设变量时不进入这个分支，
     * 健康路径上只多一次比较。用来在真机上验证"缺口恢复后读 AL"——断链路的实验
     * 最短也会越过容错阈值，那段代码否则永远走不到。
     */
    if (session->fault_drop_at_exchange != 0U &&
        session->exchange == session->fault_drop_at_exchange) {
        session->report->actual_wkc = 0;
    }
    /*
     * 收包后立刻打点，把周期尾部分成三段：收包 / 邮箱推进 / 3×FPRD(0x0300)。
     * timing 的 round_trip 从发到"最后一个 FPRD 之后"，把后两段一起算了进去，
     * 因此 1.077 ms 的往返极值无法回答"时间花在收帧上还是在主站自己的诊断读上"。
     */
    tail_timing_valid = clock_gettime(CLOCK_MONOTONIC, &receive_done) == 0;

    /*
     * P4.1: 周期内的邮箱推进调用。
     *
     * P8.2 更正：这句注释原写"让 SDO 慢速通道（P4.3 的观察线程）与周期共存"，
     * 与实际不符。两个处理器都只对 mbxhandlerstate == ECT_MBXH_CYCLIC 的从站干活
     * （ec_main.c:1245 与 :1531 的分派），而这个状态由 ecx_slavembxcyclic 设置，
     * 全仓没有一处调用它；发送侧的队列也是空的。所以这个调用目前一次 I/O 都不做。
     * 观察线程的 SDO 往返走的是 SOEM 自己的直接阻塞路径，在它自己的线程里完成，
     * 不经过这里。
     *
     * 这解释了实测为什么是 3.9 µs，也界定了它的峰值：收件处理器遍历所有带邮箱的
     * 从站（mbxstatuslength），对每个只做一次模式比较，所以代价与从站数量成正比、
     * 比例常数是一次比较，没有超时可言。**这个"有界"的前提是没有从站进入循环邮箱
     * 模式**——一旦有，这一段会长出真的 FPRD/FPWR，每次带 EC_TIMEOUTRET（2000 µs）
     * 超时，那时它必须被算进 tail_blocking_budget_ns，而不能继续当微秒级的常数。
     *
     * 保留调用不动：开销可忽略，而一旦将来真的启用循环邮箱模式，这里就是它在
     * 周期里的落点。但要清楚它现在不在做那件注释所说的事。
     */
    ecx_mbxhandler(&session->context, 0, 4);
    if (tail_timing_valid && clock_gettime(CLOCK_MONOTONIC, &mailbox_done) != 0)
    {
        tail_timing_valid = false;
    }

    /* P4.4: 周期内读取错误计数器（0x0300-0x0313）。
     * FPRD 使用从站配置地址（configadr），不是位置序号。
     * 0x0300 起 20 字节：0x0300-0x030F 的四个计数器，加 0x0310 起的丢失链计数。
     *
     * **每拍只读一根轴，轮着来**（2026-09-29 改）。原先是一拍把全部轴读完，
     * 九轴时九次 FPRD 挤在同一拍里，实测该拍尾部最坏 930–1010 µs，越过整个
     * 1 ms 周期；改成每拍一根之后单拍只剩一次的量。见下面采样分支里的说明。
     *
     * 抽样 + 承压跳过（见文件顶部两个宏）：不是每个周期都读，本周期已经出问题
     * （WKC 不符或收包段超常）时也不读。跳过与"读失败"分开记账，避免把跳过的
     * 周期伪装成读不到的周期。 */
    {
        bool wkc_ok_now = session->report->actual_wkc > 0 &&
                          session->report->actual_wkc == (int)session->report->expected_wkc;
        uint64_t receive_span_ns = 0U;

        if (tail_timing_valid)
        {
            /* 名字带 tail_ 前缀：函数作用域里已有同名的 receive_done_ns（尾部计时用），
             * 不加前缀会触发 -Wshadow。 */
            uint64_t tail_send_end_ns = (uint64_t)send_end.tv_sec * UINT64_C(1000000000) +
                                        (uint64_t)send_end.tv_nsec;
            uint64_t tail_receive_done_ns =
                (uint64_t)receive_done.tv_sec * UINT64_C(1000000000) +
                (uint64_t)receive_done.tv_nsec;

            receive_span_ns = tail_receive_done_ns - tail_send_end_ns;
            /*
             * 收包段的实测上限，只上报、不参与任何取值（超时已回到固定值）。
             * 留着它是为了回答"实测离超时还有多远"——超时不随它变，这个比较才成立。
             *
             * 只收"真有帧回来"的周期：超时周期的收包段时长恒等于超时值本身，是
             * 删失数据，混进来会把上限抬到超时值上，比较就失去意义。
             */
            if (session->report->actual_wkc > 0 &&
                receive_span_ns > session->report->tail_max_receive_ok_ns)
            {
                session->report->tail_max_receive_ok_ns = receive_span_ns;
            }
        }
        if ((session->exchange % EMASTER_ERROR_COUNTER_READ_INTERVAL) != 1U)
        {
            /* 未到采样点：什么都不做，也不记账——这不是异常。 */
        }
        else if (fprd_timeout_us <= 0)
        {
            /*
             * P8.2: 预算不够，本周期整块不读。
             *
             * 这一条排在承压跳过**之前**：前者是"这台机器在当前的周期与轴数下永远
             * 读不了"，后者是"这一刻读了也没用"。一个故障周期如果同时撞上这两条，
             * 记成承压跳过就把永久性的那条盖住了——而永久性的那条正是需要人去改
             * 配置（放大周期或减轴）的那条，不能只在健康周期里才出现。
             */
            if (session->report->error_counter_skip_budget_count != UINT64_MAX)
            {
                ++session->report->error_counter_skip_budget_count;
            }
            if (session->report->first_error_counter_skip_budget_exchange == 0U)
            {
                session->report->first_error_counter_skip_budget_exchange = session->exchange;
            }
        }
        else if (!wkc_ok_now || receive_span_ns > EMASTER_ERROR_COUNTER_STRESS_NS)
        {
            if (session->report->error_counter_skip_count != UINT64_MAX)
            {
                ++session->report->error_counter_skip_count;
            }
            if (session->report->first_error_counter_skip_exchange == 0U)
            {
                session->report->first_error_counter_skip_exchange = session->exchange;
            }
        }
        else
        {
            /* 到了采样点、且本周期没出问题：本拍付一次 FPRD 的代价。
             * 记在读取之前，单位是"采样周期"（与 skip_count 同单位），不是 FPRD 次数。
             *
             * 为什么只读一根：emaster_soem_session_fprd_budget_us 给的是**每轴**额度，
             * 文档写明调用者拿它当**单次**超时用——session_start.c 的开局看门狗读就是
             * 每拍一根（那里的注释：一片只花一片的钱，把整个交接段塞进一个周期才是要
             * 避免的那件事）。这里原先把它当"全部轴加起来的总预算"用，与本文件的额度
             * 算法一起构成"总耗时不会超过一个周期"的错觉：额度按轴数除，除出来的却是
             * 单次超时，总耗时因而随轴数线性增长。九轴实测 930–1010 µs 就是这么来的。
             *
             * 代价：每根轴的刷新周期从 50 拍变成 50×轴数拍（九轴 450 ms）。这是链路
             * 诊断量而非控制量，报告里存的也只是最后一次的值，值得。 */
            if (session->report->error_counter_read_attempt_count != UINT64_MAX)
            {
                ++session->report->error_counter_read_attempt_count;
            }
            {
                /* 轮转：第 k 个采样点读第 k % 轴数 根。不新增会话状态，由交换号算出来。 */
                size_t axis =
                    (size_t)((session->exchange / EMASTER_ERROR_COUNTER_READ_INTERVAL) %
                             session->plan->axis_count);
                uint16_t configadr =
                    session->context.slavelist[emaster_soem_session_axis_slave(session, axis)].configadr;
                uint8_t error_block[20];
                int wkc = ecx_FPRD(&session->context.port, configadr, 0x0300U, sizeof(error_block),
                                   error_block, fprd_timeout_us);

                if (wkc > 0)
                {
                    session->axes[axis].error_counters_read = true;
                    memcpy(session->axes[axis].rx_error_counter, &error_block[0], 8);
                    memcpy(session->axes[axis].forwarded_rx_error_counter, &error_block[8], 4);
                    session->axes[axis].ecat_processing_unit_error_counter = error_block[12];
                    session->axes[axis].pdi_error_counter = error_block[13];
                    session->axes[axis].pdi_error_code = error_block[14];
                    /* 0x0310 起每端口一个字节：断链计数。上面三个读数分不开断链与收包超时。 */
                    memcpy(session->axes[axis].lost_link_counter, &error_block[16], 4);
                    /* 累计值，只留第一次读到的做基准，差值才是本轮的。 */
                    if (!session->axes[axis].lost_link_counter_first_valid)
                    {
                        memcpy(session->axes[axis].lost_link_counter_first, &error_block[16], 4);
                        session->axes[axis].lost_link_counter_first_valid = true;
                    }

                    /*
                     * 首周期的值原先在这里 fprintf 到 stderr。删掉：同样的字节刚刚
                     * 写进 axes[].rx_error_counter / forwarded_rx_error_counter /
                     * ecat_processing_unit_error_counter / pdi_error_*，报告里就
                     * 有——判据不该只活在日志里，而日志也不该重复报告已经有的东西。
                     * 抽样点从 exchange 1 开始（1 % 50 == 1），所以首周期必然被采到。
                     */
                }
                else
                {
                    session->axes[axis].error_counters_read = false;
                    error_counter_read_failed = true;
                    /*
                     * 本拍这一次 FPRD 带 fprd_timeout_us 超时（P8.2 起是从剩余预算里
                     * 除出来的每轴额度，不再是收包超时）。注意额度是**单次**超时：
                     * 改成一拍一根之后，它不再需要承担"全部轴加起来不越界"那件事，
                     * 那个保证本来就是错的——额度按轴数除、总耗时却按次数乘。
                     * 此前只记录"本周期没读到"，不记录发生过多少次、从哪个周期开始。
                     */
                    if (session->report->error_counter_read_fail_count != UINT64_MAX)
                    {
                        ++session->report->error_counter_read_fail_count;
                    }
                    if (session->report->first_error_counter_read_fail_exchange == 0U)
                    {
                        session->report->first_error_counter_read_fail_exchange = session->exchange;
                    }
                }
            }
        }
    }
    if (clock_gettime(CLOCK_MONOTONIC, &receive_end) != 0)
    {
        return fail_exchange(session, phase, EMASTER_CONTROL_SESSION_CYCLE_WAIT_FAILED, true);
    }
    ++session->report->cycle_count;
    matched = session->report->actual_wkc == (int)session->report->expected_wkc;
    if (!matched) {
        /*
         * 连续段的第一个不符是唯一能定因果的时刻：此前的报告只有 WKC 数值，
         * 无法区分"驱动器先掉出 OP 导致 WKC 少计"和"帧本身出问题导致 WKC 少计"。
         * 现场只在连续段首次触发一次，且只记录免费事实（见现场函数说明）。
         */
        if (session->wkc_consecutive_errors == 0U) {
            record_first_mismatch_scene(session);
        }
        /*
         * 两类故障分开计数。actual_wkc <= 0 表示"一个回帧都没有"（ecx_receive_processdata
         * 在 valid_wkc == 0 时返回 EC_NOFRAME = -1），与"帧回来了但工作计数短"是两种
         * 完全不同的故障：前者在链路/调度侧（帧根本没上来），后者在从站侧（从站不在
         * OP，不计入工作计数）。此前两者共用一组计数和一条阈值，于是"整帧未回"的
         * 长时运行证据无法与"从站掉出 OP"的现场证据互相印证。
         */
        bool is_no_frame = session->report->actual_wkc <= 0;
        /* 出错就把最近 64 拍收包打点交给观测线程打出来（本线程不写 I/O）。 */
        session->wkc_trace_dump = true;
        if (is_no_frame) {
            /*
             * 会话级哨兵，不是"本连续段的第一次"。此前用
             * no_frame_consecutive_errors == 0 做守卫，而连续段计数器在每个帧正常的
             * 周期都会清零，于是每段新的整帧缺失都会覆盖这个字段——报告里留下的
             * 是最后一段的起点，不是第一次。同文件的 first_deadline_missed_exchange
             * 等四个字段用的都是 == 0 哨兵（交换号自 ++exchange 起恒 >= 1），这里对齐。
             */
            if (session->report->wkc_no_frame_first_exchange == 0U) {
                session->report->wkc_no_frame_first_exchange = session->exchange;
            }
            ++session->no_frame_consecutive_errors;
            ++session->report->wkc_no_frame_count;
            session->report->wkc_no_frame_consecutive_errors =
                session->no_frame_consecutive_errors;
            if (session->no_frame_consecutive_errors >
                session->report->wkc_no_frame_max_consecutive_errors) {
                session->report->wkc_no_frame_max_consecutive_errors =
                    session->no_frame_consecutive_errors;
            }
        }
        ++session->wkc_consecutive_errors;
        ++session->report->wkc_error_count;
        /*
         * 只置标志，不做 I/O：观测线程同时在用同一个 SOEM 上下文做 SDO 读，
         * 在这里读寄存器会与它并发（实测段错误）。归因由观测线程消费。
         */
        /*
         * 这里**不做任何 I/O**：在错误拍上读寄存器会把实时线程推到内核 RT 限流
         * （dmesg: sched: RT throttling activated），随后会话中止。归因改在停机后
         * 单线程阶段做（emaster_soem_session_wkc_attribution_finalize）。
         */
        /*
         * 通信缺口：只记账，不参与判据。缺口期间收不到任何从站数据，所以这里记的是
         * 缺口自身；驱动器侧状态在缺口结束时读一次 AL 再落进报告（见下面的恢复分支）。
         */
        if (!session->comm_gap_open) {
            session->comm_gap_open = true;
            session->comm_gap_start_exchange = session->exchange;
            session->comm_gap_frames = 0U;
            session->report->comm_gap_last_start_exchange = session->exchange;
        }
        ++session->comm_gap_frames;
        session->report->wkc_consecutive_errors = session->wkc_consecutive_errors;
        if (session->wkc_consecutive_errors > session->report->wkc_max_consecutive_errors) {
            session->report->wkc_max_consecutive_errors = session->wkc_consecutive_errors;
        }

        /*
         * 检查是否超过配置的容错阈值。
         * 连续段用联合计数：一个回帧都没有的周期同样是"连续故障"的一部分，把它从
         * 连续段里剔出去会人为切断连续段、把一次长时间故障记账成多条短故障。
         * 累计量按类走各自的滑动窗口：整帧缺失用 no_frame 窗口，短帧用 wkc 窗口，
         * 两类阈值只被自己那类故障推动。
         *
         * 窗口而不是会话累计：累计语义让长跑必然自杀——一次发生在第 11 秒的孤立
         * 错误会一直挂在账上，等到第 50 次把一次本来健康的会话判死，而其间零连续
         * 错误、零截止时间超时、跟随误差正常（2026-09-16 台架现场）。健康与否要看
         * 眼下的错误密度，不是历史总量。
         */
        if (session->error_recovery_policy != NULL &&
            session->error_recovery_policy->wkc_recovery.enabled) {
            const emaster_error_recovery_policy_t *policy = session->error_recovery_policy;
            uint32_t consecutive_threshold;
            uint32_t total_threshold;
            uint64_t window_count;
            /* 不叫 now_ns：那是本函数的局部量，尾部采样会写它。这里另起一个名字，
             * 免得两处取值互相看不见对方的存在。 */
            uint64_t window_now_ns = 0U;

            /*
             * receive_end 是上面同一次时钟调用的结果，转换不会再失败；真失败了就用 0，
             * 窗口不推进——事件仍落在当前桶里，判定偏保守而不是偏松。
             */
            (void)monotonic_ns(&receive_end, &window_now_ns);
            if (is_no_frame) {
                consecutive_threshold = policy->no_frame_recovery.consecutive_error_threshold;
                total_threshold = policy->no_frame_recovery.total_error_threshold;
                window_count =
                    emaster_cyclic_window_record(&session->no_frame_window, window_now_ns);
                if (window_count > session->report->wkc_no_frame_window_max) {
                    session->report->wkc_no_frame_window_max = window_count;
                }
            } else {
                consecutive_threshold = policy->wkc_recovery.consecutive_error_threshold;
                total_threshold = policy->wkc_recovery.total_error_threshold;
                window_count = emaster_cyclic_window_record(&session->wkc_window, window_now_ns);
                if (window_count > session->report->wkc_short_frame_window_max) {
                    session->report->wkc_short_frame_window_max = window_count;
                }
            }
            if (session->wkc_consecutive_errors >= consecutive_threshold ||
                window_count >= total_threshold) {
                wkc_threshold_exceeded = true;
            }
        } else {
            /* 未配置策略或WKC恢复未启用，首次错误即停机（保守默认行为） */
            wkc_threshold_exceeded = true;
        }

        if (wkc_threshold_exceeded) {
            (void)fail_exchange(session, phase, EMASTER_CONTROL_SESSION_WKC_MISMATCH, true);
        }
    } else {
        /* WKC 恢复正常，重置连续错误计数（两类连续段都断在这里） */
        session->wkc_consecutive_errors = 0U;
        session->no_frame_consecutive_errors = 0U;
        session->report->wkc_consecutive_errors = 0U;
        session->report->wkc_no_frame_consecutive_errors = 0U;
        /*
         * 缺口刚恢复：记下终点与长度，并**立刻读一次 AL 状态**。
         *
         * 缺口期间主站看不到任何从站数据，"驱动器是否掉出 OP"事后只能靠这一次读
         * 回答。用寄存器广播读（不发邮箱）：刚恢复的这一拍正是最不该停下来做邮箱
         * 往返的时刻，与首次不符那一处的取法相同。
         */
        if (session->comm_gap_open) {
            uint16_t brd_value = 0U;
            const int brd_wkc =
                ecx_BRD(&session->context.port, 0, ECT_REG_ALSTAT,
                        (uint16_t)sizeof(brd_value), &brd_value,
                        EMASTER_FIRST_MISMATCH_AL_TIMEOUT_US);

            session->comm_gap_open = false;
            session->report->comm_gap_last_end_exchange = session->exchange;
            session->report->comm_gap_last_frames = session->comm_gap_frames;
            if (brd_wkc > 0) {
                session->report->comm_gap_recovered_al_state =
                    (uint16_t)(etohs(brd_value) & UINT16_C(0x000F));
                session->report->comm_gap_recovered_al_valid = true;
            }
        }
    }
    memset(&timing, 0, sizeof(timing));
    timing.exchange = session->exchange;
    timing.host_time_valid = true;
    timing.scheduled_send_ns = deadline_ns;
    timing.host_send_start_ns =
        (uint64_t)send_start.tv_sec * UINT64_C(1000000000) + (uint64_t)send_start.tv_nsec;
    timing.host_send_end_ns =
        (uint64_t)send_end.tv_sec * UINT64_C(1000000000) + (uint64_t)send_end.tv_nsec;
    timing.host_receive_end_ns =
        (uint64_t)receive_end.tv_sec * UINT64_C(1000000000) + (uint64_t)receive_end.tv_nsec;
    timing.dc_time_valid = session->dc_required && session->context.DCtime > 0;
    timing.dc_time_ns = session->context.DCtime;
    timing.wkc_match = matched;
    for (size_t axis = 0U; axis < session->plan->axis_count; ++axis)
    {
        const emaster_operation_profile_t *operation =
            session->plan->axes[axis].operation_profile;
        if (!emaster_cyclic_timing_stats_record(
                &session->axes[axis].timing, &timing, session->plan->cycle_ns,
                operation->process_data_phase_ns, operation->sync0_shift_ns,
                session->context.slavelist[
                    emaster_soem_session_axis_slave(session, axis)].pdelay))
        {
            return fail_exchange(session, phase, EMASTER_CONTROL_SESSION_AUDIT_FAILED, true);
        }
    }
    /*
     * 周期现场入环，放在审计输出之前：不符的那些周期和终止会话的最后几个周期
     * 本身就是要看的一段，不能因为后面的提前 return 而漏掉。
     */
    {
        const emaster_cyclic_timing_stats_t *host_stats = &session->axes[0].timing;
        uint64_t send_start_ns = 0U;
        uint64_t send_end_ns = 0U;
        uint64_t total_ns = 0U;
        uint64_t send_duration_ns = 0U;
        uint64_t receive_duration_ns = 0U;
        uint64_t mailbox_duration_ns = 0U;
        uint64_t error_counter_duration_ns = 0U;

        memset(&trace_sample, 0, sizeof(trace_sample));
        trace_sample.exchange = session->exchange;
        trace_sample.wkc = session->report->actual_wkc;
        if (!matched)
        {
            trace_sample.flags |= EMASTER_CYCLE_TRACE_FLAG_WKC_MISMATCH;
        }
        if (error_counter_read_failed)
        {
            trace_sample.flags |= EMASTER_CYCLE_TRACE_FLAG_ERROR_COUNTER_READ_FAILED;
        }
        /*
         * 发送迟到与 SYNC0 裕量取自轴 1 的统计：主机时间戳三轴共用，DC 相位在
         * 参考从站（位置 1）上定义，三轴不会各自不同。scheduled 必须等于本周期的
         * deadline，否则这份统计还停在上一次成功记录的周期上，值不是本周期的。
         */
        bool stats_belong_to_cycle = host_stats->last_scheduled_send_ns == deadline_ns;

        if (stats_belong_to_cycle)
        {
            uint64_t scheduled = host_stats->last_scheduled_send_ns;
            uint64_t started = host_stats->last_host_send_start_ns;

            trace_sample.send_lateness_ns =
                started >= scheduled
                    ? (int32_t)((started - scheduled) > (uint64_t)INT32_MAX
                                    ? INT32_MAX
                                    : (started - scheduled))
                    : (int32_t)((scheduled - started) > (uint64_t)INT32_MAX
                                    ? INT32_MIN
                                    : -(int64_t)(scheduled - started));
        }
        trace_sample.sync0_margin_ns = stats_belong_to_cycle && host_stats->last_dc_sample_valid
                                           ? (int32_t)host_stats->last_sync0_margin_ns
                                           : INT32_MIN;
        trace_sample.frame_interval_ns = clamp_u32(session->frame_interval_ns);
        if (tail_timing_valid && monotonic_ns(&receive_done, &receive_done_ns) &&
            monotonic_ns(&mailbox_done, &mailbox_done_ns) &&
            monotonic_ns(&receive_end, &receive_end_ns) &&
            monotonic_ns(&send_start, &send_start_ns) && monotonic_ns(&send_end, &send_end_ns))
        {
            send_duration_ns = send_end_ns - send_start_ns;
            receive_duration_ns = receive_done_ns - send_end_ns;
            mailbox_duration_ns = mailbox_done_ns - receive_done_ns;
            error_counter_duration_ns = receive_end_ns - mailbox_done_ns;
            total_ns = receive_end_ns - send_start_ns;
            trace_sample.send_duration_ns = clamp_u32(send_duration_ns);
            trace_sample.receive_duration_ns = clamp_u32(receive_duration_ns);
            trace_sample.mailbox_duration_ns = clamp_u32(mailbox_duration_ns);
            trace_sample.error_counter_duration_ns = clamp_u32(error_counter_duration_ns);
            if (receive_duration_ns > session->report->tail_max_receive_ns)
            {
                session->report->tail_max_receive_ns = receive_duration_ns;
            }
            if (mailbox_duration_ns > session->report->tail_max_mailbox_ns)
            {
                session->report->tail_max_mailbox_ns = mailbox_duration_ns;
            }
            if (error_counter_duration_ns > session->report->tail_max_error_counter_ns)
            {
                session->report->tail_max_error_counter_ns = error_counter_duration_ns;
            }
            if (total_ns > (uint64_t)session->plan->cycle_ns)
            {
                if (session->report->over_budget_cycle_count != UINT64_MAX)
                {
                    ++session->report->over_budget_cycle_count;
                }
                if (session->report->first_over_budget_exchange == 0U)
                {
                    session->report->first_over_budget_exchange = session->exchange;
                }
            }
        }
        timing_excursions_record(session->report, trace_sample.send_lateness_ns,
                                 receive_duration_ns, trace_sample.sync0_margin_ns,
                                 session->exchange);
        cycle_trace_push(&session->report->cycle_trace, &trace_sample);
    }
    for (size_t axis = 0U; axis < session->plan->axis_count; ++axis) {
        if (!emaster_cia_process_image_audit_output(
                &session->images[axis], &session->report->audit, phase,
                emaster_soem_session_axis_slave(session, axis), session->exchange, matched)) {
            return matched
                       ? fail_exchange(session, phase, EMASTER_CONTROL_SESSION_AUDIT_FAILED, true)
                       : EMASTER_CONTROL_SESSION_WKC_MISMATCH;
        }
    }
    /*
     * 周期尾部未覆盖段：receive_end 之后到这里之间的耗时。中间是 timing 统计、
     * 现场入环和逐轴 PDO 审计输出——此前没有计时点，于是"某个周期超过 1 ms"这件事
     * 报告无法回答时间花在主站自己的哪一段上，还是根本不在主站里（被外部抢占）。
     * 探针放在这里而不是各段之前，是为了拿到整段的合计。
     */
    uint64_t tail_uncovered_ns = 0U;
    {
        struct timespec tail_probe;

        if (clock_gettime(CLOCK_MONOTONIC, &tail_probe) == 0 &&
            monotonic_ns(&receive_end, &receive_end_ns))
        {
            uint64_t probe_ns = (uint64_t)tail_probe.tv_sec * UINT64_C(1000000000) +
                                (uint64_t)tail_probe.tv_nsec;

            if (probe_ns >= receive_end_ns)
            {
                tail_uncovered_ns = probe_ns - receive_end_ns;
                if (tail_uncovered_ns > session->report->tail_uncovered_max_ns)
                {
                    session->report->tail_uncovered_max_ns = tail_uncovered_ns;
                    session->report->tail_uncovered_max_exchange = session->exchange;
                }
            }
        }
    }
    /*
     * WKC 容错策略：单次或少量WKC错误可以容忍，只有持续或频繁错误才停机。
     * 这样可以避免瞬态干扰导致的误停机，同时保持对严重通信故障的响应。
     *
     * 判据复用初段算出的结果而不是在这里重算：滑动窗口的记账只能做一次，重算既会
     * 把同一个错误数两遍，也会让这里的语义和初段各自漂移（此前这里用的是两类混合的
     * 会话累计量，整帧缺失没有被单独看待）。副作用是"未配置策略"现在与初段一致地
     * 首次错误即停机——此前这里会容忍，与同文件初段的注释相互矛盾。
     */
    if (!matched) {
        if (wkc_threshold_exceeded) {
            emaster_soem_session_latch_failure(session,
                                                EMASTER_CONTROL_SESSION_WKC_MISMATCH);
            return EMASTER_CONTROL_SESSION_WKC_MISMATCH;
        }
        /* 未达阈值，记录但继续运行 */
        return EMASTER_CONTROL_SESSION_OK;
    }
    if (session->dc_required &&
        !emaster_cycle_clock_observe_dc(&session->clock, session->context.DCtime)) {
        emaster_soem_session_latch_failure(session,
                                            EMASTER_CONTROL_SESSION_DC_SYNC_FAILED);
        return fail_exchange(session, phase, EMASTER_CONTROL_SESSION_DC_SYNC_FAILED, true);
    }
    if (!emaster_cycle_clock_sample(&session->clock, &now_ns, &next_deadline_ns)) {
        session->report->cycle_deadline_missed |= session->clock.deadline_missed;
        if (session->clock.deadline_missed)
        {
            emaster_soem_session_note_deadline_missed(session);
            if (session->report->first_deadline_missed_exchange == 0U)
            {
                /* 此处已在 ++exchange 之后，本次超限对应的周期号就是 exchange。 */
                session->report->first_deadline_missed_exchange = session->exchange;
            }
            /*
             * 超限那一周期的两个归因量：驱动器看到的帧距，以及主站自己的未覆盖尾部。
             * 二者一起才能回答"这 1 ms 是主站的活干多了，还是被外部抢占、帧距被拉长"。
             */
            session->report->deadline_miss_frame_interval_ns = session->frame_interval_ns;
            session->report->deadline_miss_tail_uncovered_ns = tail_uncovered_ns;
            /*
             * 帧已收发完毕，仅周期末尾检查超限。本周期控制输出已写入，
             * 允许按策略恢复而不丢弃本次成果。
             */
            if (emaster_soem_session_try_deadline_recovery(session))
            {
                return EMASTER_CONTROL_SESSION_OK;
            }
            emaster_soem_session_latch_failure(
                session, EMASTER_CONTROL_SESSION_CYCLE_DEADLINE_MISSED);
        }
        return fail_exchange(session, phase,
                             session->clock.deadline_missed
                                 ? EMASTER_CONTROL_SESSION_CYCLE_DEADLINE_MISSED
                                 : EMASTER_CONTROL_SESSION_CYCLE_WAIT_FAILED,
                             true);
    }
    /*
     * P9.2: 本拍的所有记账都做完之后取一次错误环。放在最后是因为它的代价与位置无关
     * （空环时只比一次头尾，不取锁），而放在最后能保证任何一条提前返回的失败路径
     * 都不会让这一段挤掉后面的截止期判定——截止期判定决定这一轮跑不跑下去，比一条
     * 诊断记录重要。漏取的那些由停机收尾那次补上。
     */
    emaster_soem_drain_errors(session);
    return EMASTER_CONTROL_SESSION_OK;
}
