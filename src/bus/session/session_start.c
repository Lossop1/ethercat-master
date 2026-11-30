#include "session_internal.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static bool any_slave_state_error(const ecx_contextt *context) {
    int slave;

    if (context == NULL) {
        return true;
    }
    for (slave = 1; slave <= context->slavecount; ++slave) {
        if ((context->slavelist[slave].state & EC_STATE_ERROR) != 0U) {
            return true;
        }
    }
    return false;
}

/*
 * P11.3: 交接段读 ESC 看门狗寄存器时，同一个轴最多试几次。
 *
 * 每次的额度是从周期预算里除出来的每轴额度（五轴 1 ms 时约 150 µs），而健康的
 * FPRD 实测在 85–150 µs 之间——一次不成功是常态。三次的上限是"再读不到就别读了"：
 * 最坏多花 轴数 × 3 个周期（五轴 15 ms），相对整个启动流程可以忽略，而读不到
 * 只是一份供人核对的静态配置缺失，不该拖住后面的交接。
 */
#define EMASTER_HANDOVER_WATCHDOG_ATTEMPTS 3U

/*
 * 首拍目标写什么：按运行方案为这个模式声明的量给"静止/保持值"，不按模式号认。
 *
 *   位置 → 当前实际位置（停在原地；写 0 会让一使能就朝原点猛走）
 *   速度 → 0（0 counts/s 就是停）
 *   力矩 → 0（不出力）
 *   回零 → 当前实际位置（本模式没有周期目标，过程数据里压根不写这一路）
 *
 * mode_value 是 decode_input 解出来的**本模式那个量**（位置模式 6064、速度模式
 * 606C、力矩模式 6077），不是"位置"。过去这里不分模式，一律把 mode_value 当保持
 * 目标写回去，在速度模式下就成了"按你进 OP 时的那个速度接着跑"。
 *
 * 2026-10-15 良质 9 轴 CSV 台架实测：那一帧写出去的正是各轴进 OP 时的漂移速度
 * （+5/−3/−2/−5/+2/+2 counts/s，读数本就是 0 的三台写的是 0），随后收到非零的
 * 那几台全跑了、收到 0 的三台一台没动。速度环自己收不住是驱动器侧的事，但"接着
 * 漂"这一帧是主站发出去的——主站不该发一个没人下过的速度。
 */
static int32_t hold_target_value(const emaster_session_axis_plan_t *plan_axis,
                                 int32_t mode_value)
{
    if (plan_axis->operation_mode != NULL &&
        plan_axis->operation_mode->quantity != EMASTER_MODE_QUANTITY_POSITION &&
        plan_axis->operation_mode->quantity != EMASTER_MODE_QUANTITY_NONE)
    {
        return 0;
    }
    return mode_value;
}

/*
 * 从站确认进入 OP 后，使用最后一次 OP 过程数据建立保持目标和相对运动起点
 * SAFE-OP 位置只保留为观察值，不参与目标计算
 */
static emaster_control_session_status_t prepare_op_position(
    emaster_soem_session_t *session)
{
    size_t axis_index;

    for (axis_index = 0U; axis_index < session->plan->axis_count; ++axis_index)
    {
        const ec_slavet *slave = &session->context.slavelist[
            emaster_soem_session_axis_slave(session, axis_index)];
        emaster_control_session_axis_result_t *axis = &session->axes[axis_index];
        int8_t mode_display;
        uint16_t status_word;
        int32_t mode_value;
        int32_t actual_position;

        if (!emaster_cia_process_image_decode_input(
                &session->images[axis_index], slave->inputs, slave->Ibytes,
                &mode_display, &status_word, &mode_value))
        {
            return EMASTER_CONTROL_SESSION_FEEDBACK_INVALID;
        }
        /*
         * initial_actual_position 与 actual_positions 收的是**位置**，而 mode_value 在
         * 速度/力矩模式下是速度/力矩。塞进去的话，报告与状态口会把一个速度当位置报给
         * 客户，位置通道的判据也拿它当位置比。所以这里另取 6064；取不到才退回保持值
         * （位置与回零模式下保持值就是位置）。
         */
        if (!emaster_cia_process_image_feedback(&session->images[axis_index],
                                                 EMASTER_CIA_FEEDBACK_POSITION,
                                                 &actual_position))
        {
            actual_position =
                hold_target_value(&session->plan->axes[axis_index], mode_value);
        }
        axis->input_decoded = true;
        axis->mode_display = mode_display;
        axis->status_word = status_word;
        axis->initial_actual_position = actual_position;
        (void)emaster_soem_axis_set_feedback(&session->plan->axes[axis_index], axis,
                                              mode_value);
        axis->target_position = session->plan->motion_profile != NULL &&
                                        session->plan->motion_profile->trajectory ==
                                            EMASTER_MOTION_TRAJECTORY_CONSTANT_VELOCITY
                                    ? 0
                                    : hold_target_value(&session->plan->axes[axis_index],
                                                        mode_value);
        session->status_words[axis_index] = status_word;
        if (session->plan->motion_profile != NULL ||
            session->position_target_source != NULL)
        {
            session->actual_positions[axis_index] = actual_position;
            session->target_positions[axis_index] = session->axes[axis_index].target_position;
        }
        if (!emaster_cia_process_image_update_output(
                &session->plan->axes[axis_index], &session->images[axis_index],
                UINT16_C(0), axis->target_position, slave->outputs, slave->Obytes))
        {
            return EMASTER_CONTROL_SESSION_PROCESS_MAP_FAILED;
        }
    }
    if (session->plan->motion_profile != NULL)
    {
        if (session->plan->motion_profile->trajectory ==
            EMASTER_MOTION_TRAJECTORY_RELATIVE_LINEAR_POSITION)
        {
            emaster_relative_motion_status_t motion_status = emaster_relative_motion_init(
                session->plan->motion_profile, session->motion_axis_configs,
                session->motion_scales, session->target_positions,
                session->plan->axis_count, session->plan->cycle_ns,
                session->motion_axes, &session->motion);
            if (motion_status != EMASTER_RELATIVE_MOTION_ACTIVE)
                return EMASTER_CONTROL_SESSION_MOTION_INVALID;
            for (axis_index = 0U; axis_index < session->plan->axis_count; ++axis_index)
            {
                if (!emaster_relative_motion_axis_within_software_limits(
                        &session->motion_axes[axis_index],
                        session->axes[axis_index].software_position_limit_min,
                        session->axes[axis_index].software_position_limit_max))
                    return EMASTER_CONTROL_SESSION_MOTION_INVALID;
                session->axes[axis_index].motion_final_position =
                    session->motion_axes[axis_index].final_position;
                session->axes[axis_index].max_following_error_counts =
                    session->motion_axes[axis_index].max_following_error_counts;
            }
            session->motion_prepared = true;
        }
        else if (session->plan->motion_profile->trajectory ==
                 EMASTER_MOTION_TRAJECTORY_CONSTANT_VELOCITY)
        {
            if (!emaster_velocity_motion_init(
                    session->plan->motion_profile, session->motion_axis_configs,
                    session->motion_scales, session->plan->axis_count,
                    session->plan->cycle_ns, session->velocity_axes,
                    &session->velocity_motion))
                return EMASTER_CONTROL_SESSION_MOTION_INVALID;
            for (axis_index = 0U; axis_index < session->plan->axis_count; ++axis_index)
                session->axes[axis_index].max_following_error_counts =
                    session->velocity_axes[axis_index].max_velocity_error;
            session->velocity_motion_prepared = true;
        }
    }
    return EMASTER_CONTROL_SESSION_OK;
}

/*
 * P8.4: 读回 ESC 的两个看门狗寄存器。
 *
 * 0x0400 ESC DL Control 与 0x0420 Watchdog Time PDI 决定驱动器什么时候判定
 * "过程数据没按时到"——AL 0x001A 的门槛就是后者。全树（含 external/SOEM）此前
 * 零引用，于是实际生效的一直是 ESC 的上电默认值，既不是主站选的，也从没核对过。
 *
 * P11.3: 原先这里一次把所有轴读完，每轴两次 FPRD 各带 EC_TIMEOUTRET（2000 µs）。
 * 那一段排在 OP 请求循环之外，期间一帧过程数据都不发，实测让周期线程连续占核
 * 852 µs——足以越过一个周期边界，被周期时钟判成截止超时。现在改成一次只读一个轴，
 * 由调用方塞进 OP 请求循环：每轮照常交换一帧，之后只做这一个动作。
 *
 * 超时改用与周期内诊断读同一份的每轴额度（emaster_soem_session_fprd_budget_us），
 * 不再用 EC_TIMEOUTRET：后者是"总线整体失败"的判据，而这里要守的是周期预算——
 * 十个 2 ms 的超时叠起来是 20 ms，那是二十个周期。额度为 0 表示这台配置读不起，
 * 本轴直接记失败。
 *
 * 读失败不算启动失败：这里的目的只是把值取回来给人核对，不是一个判据，所以失败
 * 只把 esc_registers_read 置 false 并返回 false，由调用方决定要不要再来一次。
 * 返回值就是"这个轴读全了没有"，调用方据此重试——额度只有 150 µs 上下，而健康
 * 的 FPRD 实测在 85–150 µs 之间，一次不成功是常态而不是异常。
 */
static bool read_esc_watchdog_register_step(emaster_soem_session_t *session,
                                            size_t axis_index, int timeout_us)
{
    emaster_control_session_axis_result_t *axis_result = &session->axes[axis_index];
    uint16_t configadr = session->context.slavelist[
        emaster_soem_session_axis_slave(session, axis_index)].configadr;
    uint8_t raw[2];
    bool ok = true;

    /* 两个都是 16 位小端寄存器，读到之后按小端拼回原值。 */
    if (timeout_us <= 0 ||
        ecx_FPRD(&session->context.port, configadr, 0x0400U, sizeof(raw), raw,
                 timeout_us) <= 0) {
        ok = false;
    } else {
        axis_result->esc_dl_control =
            (uint16_t)((uint16_t)raw[0] | ((uint16_t)raw[1] << 8));
    }
    if (ok) {
        if (ecx_FPRD(&session->context.port, configadr, 0x0420U, sizeof(raw), raw,
                     timeout_us) <= 0) {
            ok = false;
        } else {
            axis_result->esc_watchdog_pdi =
                (uint16_t)((uint16_t)raw[0] | ((uint16_t)raw[1] << 8));
        }
    }
    axis_result->esc_registers_read = ok;
    if (!ok) {
        fprintf(stderr, "[P8.4] 轴 %zu 的 ESC 看门狗寄存器读取失败\n", axis_index);
    }
    return ok;
}

/* 交接段的分片计时：两个单调时钟读数相减。失败返回 0，调用者保留原值。 */
static uint64_t handover_slice_elapsed_ns(const struct timespec *start)
{
    struct timespec end;

    if (start == NULL || clock_gettime(CLOCK_MONOTONIC, &end) != 0 ||
        end.tv_sec < start->tv_sec ||
        (end.tv_sec == start->tv_sec && end.tv_nsec < start->tv_nsec))
    {
        return 0U;
    }
    return (uint64_t)(end.tv_sec - start->tv_sec) * UINT64_C(1000000000) +
           (uint64_t)(end.tv_nsec - start->tv_nsec);
}

emaster_control_session_status_t emaster_soem_session_start(emaster_soem_session_t *session) {
    size_t axis_index;
    emaster_control_session_status_t status;

    for (axis_index = 0U; axis_index < session->plan->axis_count; ++axis_index) {
        const emaster_session_axis_plan_t *axis = &session->plan->axes[axis_index];
        ec_slavet *slave = &session->context.slavelist[
            emaster_soem_session_axis_slave(session, axis_index)];

        session->axes[axis_index].output_initialized = emaster_cia_process_image_prepare_output(
            axis, &session->images[axis_index], slave->outputs, slave->Obytes);
        if (!session->axes[axis_index].output_initialized) {
            status = EMASTER_CONTROL_SESSION_PROCESS_MAP_FAILED;
            return status;
        }
    }
    if (!emaster_session_observer_prepare_audit(
            session->plan, session->images, session->transition_cycles, &session->report->audit)) {
        status = EMASTER_CONTROL_SESSION_AUDIT_FAILED;
        return status;
    }
    session->report->expected_wkc = (uint16_t)(session->context.grouplist[0].outputsWKC * 2U +
                                               session->context.grouplist[0].inputsWKC);
    if (!emaster_cycle_clock_init(&session->clock, session->plan->cycle_ns,
                                  session->plan->process_data_phase_ns)) {
        status = EMASTER_CONTROL_SESSION_CYCLE_WAIT_FAILED;
        return status;
    }
    session->cycle_output_active = true;
    session->report->process_data_phase_ns = session->plan->process_data_phase_ns;
    session->report->dc_startup_cycles_requested = session->plan->dc_startup_cycles;

    /* SAFE-OP 首次周期反馈用于锁定 CSP 当前实际位置，控制字仍保持为零。 */
    status = emaster_soem_session_exchange(session, EMASTER_AUDIT_PHASE_SAFEOP_INITIALIZATION);
    if (status != EMASTER_CONTROL_SESSION_OK) {
        return status;
    }
    for (axis_index = 0U; axis_index < session->plan->axis_count; ++axis_index) {
        const ec_slavet *slave = &session->context.slavelist[
            emaster_soem_session_axis_slave(session, axis_index)];
        int8_t mode_display;
        uint16_t status_word;
        int32_t actual_position;
        int32_t safeop_position;

        session->axes[axis_index].input_decoded = emaster_cia_process_image_decode_input(
            &session->images[axis_index], slave->inputs, slave->Ibytes, &mode_display, &status_word,
            &actual_position);
        if (!session->axes[axis_index].input_decoded) {
            status = EMASTER_CONTROL_SESSION_FEEDBACK_INVALID;
            return status;
        }
        if (!emaster_cia_process_image_audit_input(
                &session->images[axis_index], &session->report->audit,
                EMASTER_AUDIT_PHASE_SAFEOP_INITIALIZATION,
                emaster_soem_session_axis_slave(session, axis_index), session->exchange)) {
            status = EMASTER_CONTROL_SESSION_AUDIT_FAILED;
            return status;
        }
        session->axes[axis_index].requested_mode =
            session->plan->axes[axis_index].operation_mode->value;
        if (!session->images[axis_index].tx_mode_available)
        {
            /* 固定 PDO 没有 6061 字段，复用 SAFE-OP SDO 读回，避免 OP 中再次访问邮箱。 */
            session->axes[axis_index].mode_display_sdo_read =
                session->axes[axis_index].safeop_mode_display_sdo_read;
            session->axes[axis_index].mode_display_sdo =
                session->axes[axis_index].safeop_mode_display_sdo;
            session->axes[axis_index].mode_display =
                session->axes[axis_index].mode_display_sdo;
        }
        if (session->images[axis_index].tx_mode_available)
        {
            session->axes[axis_index].mode_display = mode_display;
        }
        session->axes[axis_index].status_word = status_word;
        /*
         * safeop_actual_position 是**位置**观察值。速度与力矩模式下 decode_input 给的是
         * 606C/6077，塞进这个键等于把一个速度当位置报给客户，所以这里另取 6064；
         * 取不到才退回保持值（位置与回零模式下保持值就是位置）。
         */
        if (!emaster_cia_process_image_feedback(&session->images[axis_index],
                                                 EMASTER_CIA_FEEDBACK_POSITION,
                                                 &safeop_position))
        {
            safeop_position = hold_target_value(&session->plan->axes[axis_index],
                                                actual_position);
        }
        session->axes[axis_index].safeop_actual_position = safeop_position;
        (void)emaster_soem_axis_set_feedback(&session->plan->axes[axis_index],
                                              &session->axes[axis_index], actual_position);
        /*
         * 第一拍的目标值：位置模式取当前实际位置（停在原地），速度与力矩模式取 0
         * （停、不出力）。取哪个由运行方案为这个模式声明的量决定，见 hold_target_value。
         */
        session->axes[axis_index].target_position =
            hold_target_value(&session->plan->axes[axis_index], actual_position);
        if (session->plan->motion_profile != NULL ||
            session->position_target_source != NULL) {
            session->actual_positions[axis_index] = safeop_position;
            session->target_positions[axis_index] = session->axes[axis_index].target_position;
        }
        if (!emaster_cia_process_image_update_output(
                &session->plan->axes[axis_index], &session->images[axis_index], UINT16_C(0),
                session->axes[axis_index].target_position,
                session->context.slavelist[
                    emaster_soem_session_axis_slave(session, axis_index)].outputs,
                session->context.slavelist[
                    emaster_soem_session_axis_slave(session, axis_index)].Obytes)) {
            status = EMASTER_CONTROL_SESSION_PROCESS_MAP_FAILED;
            return status;
        }
    }
    /*
     * SAFE-OP 的 6064 只作为现场观察值，不在这里建立运动起点
     * 驱动器可能在切入 OP 时完成位置初始化，运动起点必须来自 OP 首个有效反馈
     */
    session->motion_prepared = false;
    if (session->dc_required) {
        uint64_t startup_cycle;
        uint64_t max_startup_exchanges;
        uint32_t stable_cycles = 0U;

        if ((uint64_t)session->plan->dc_startup_cycles >
            (UINT64_MAX - session->transition_cycles) / UINT64_C(2))
        {
            return EMASTER_CONTROL_SESSION_DC_SYNC_FAILED;
        }
        max_startup_exchanges =
            (uint64_t)session->plan->dc_startup_cycles * UINT64_C(2) +
            session->transition_cycles;

        session->report->dc_startup_cycles_completed = 0U;
        for (startup_cycle = 0U; startup_cycle < max_startup_exchanges;
             ++startup_cycle) {
            bool sample_safe = true;

            status =
                emaster_soem_session_exchange(session, EMASTER_AUDIT_PHASE_SAFEOP_INITIALIZATION);
            if (status != EMASTER_CONTROL_SESSION_OK) {
                return status;
            }
            ++session->report->dc_startup_exchanges;
            for (axis_index = 0U; axis_index < session->plan->axis_count; ++axis_index)
            {
                if (session->plan->axes[axis_index].operation_profile->sync_strategy ==
                        EMASTER_SYNC_STRATEGY_DC &&
                    !emaster_cyclic_timing_last_sample_is_safe(
                        &session->axes[axis_index].timing))
                {
                    sample_safe = false;
                    break;
                }
            }
            if (sample_safe)
            {
                ++stable_cycles;
            }
            else
            {
                stable_cycles = 0U;
            }
            session->report->dc_startup_cycles_completed = stable_cycles;
            if (stable_cycles >= session->plan->dc_startup_cycles)
            {
                break;
            }
            /*
             * 走同一个 accessor（P12.1）：这条停机只可能由回调发起（命令口要等
             * 命令服务器起来，那时早已过了 DC 启动段），但读点必须共用一个，否则
             * "谁在读停机请求"就有两处，两处再各自演化就是原来的病。
             */
            if (emaster_soem_session_stop_requested(session)) {
                session->report->stop_requested = true;
                if (session->report->stop_source == EMASTER_STOP_SOURCE_NONE)
                {
                    session->report->stop_source = EMASTER_STOP_SOURCE_APPLICATION;
                }
                return status;
            }
        }
        if (!session->clock.dc_feedback_valid ||
            stable_cycles < session->plan->dc_startup_cycles) {
            status = EMASTER_CONTROL_SESSION_DC_SYNC_FAILED;
            return status;
        }
        session->report->dc_startup_stable = true;
        for (axis_index = 0U; axis_index < session->plan->axis_count; ++axis_index) {
            if (session->plan->axes[axis_index].operation_profile->sync_strategy ==
                    EMASTER_SYNC_STRATEGY_DC &&
                !emaster_cyclic_timing_last_sample_is_safe(
                    &session->axes[axis_index].timing)) {
                session->report->dc_startup_stable = false;
                status = EMASTER_CONTROL_SESSION_DC_SYNC_FAILED;
                return status;
            }
        }
        session->report->dc_startup_phase_error_ns =
            emaster_cycle_clock_phase_error_ns(&session->clock);
    }

    {
        emaster_safety_conditions_t conditions;
        emaster_safety_decision_t decision;

        for (axis_index = 0U; axis_index < session->plan->axis_count; ++axis_index) {
            emaster_control_session_axis_result_t *axis = &session->axes[axis_index];

            axis->mode_display_match = axis->mode_display == axis->requested_mode;
        }
        memset(&conditions, 0, sizeof(conditions));
        conditions.topology_verified = true;
        conditions.pdo_verified = true;
        conditions.output_initialized = true;
        conditions.communication_healthy = true;
        conditions.command_valid = session->plan->motion_profile == NULL ||
                                   session->plan->motion_profile->approval ==
                                       EMASTER_MOTION_PROFILE_APPROVED;
        conditions.feedback_valid = true;
        /* 动态 PDO 的 6061 在进入 OP 后确认；固定 PDO 以 SAFE-OP 的 6060 写后读回作为前提 */
        conditions.mode_confirmed = true;
        for (axis_index = 0U; axis_index < session->plan->axis_count; ++axis_index)
        {
            if (!session->images[axis_index].tx_mode_available)
            {
                const emaster_control_session_axis_result_t *axis =
                    &session->axes[axis_index];

                conditions.mode_confirmed &= axis->mode_command_sdo_read &&
                                             axis->mode_command_sdo == axis->requested_mode;
            }
        }
        conditions.synchronization_healthy = !session->dc_required ||
                                             session->report->dc_startup_stable;
        conditions.target_valid = session->plan->motion_profile == NULL ||
                                  session->motion_prepared;
        conditions.drive_limit_inactive = true;
        conditions.enable_authorized = true;
        if (!emaster_safety_evaluate(&conditions, &decision)) {
            return EMASTER_CONTROL_SESSION_CONTROLLER_FAILED;
        }
        session->report->safety_blocking_reasons = decision.blocking_reasons;
        session->report->safety_control_permitted = decision.control_permitted;
    }

    /*
     * OP 请求期间交替交换已锁定目标的 PDO 和读取 AL 状态。状态读取的耗时仍计入
     * 同一周期预算，超时由周期时钟报告，不能把状态检查成功等同于周期时序正确。
     */
    session->context.slavelist[0].state = EC_STATE_OPERATIONAL;
    if (ecx_writestate(&session->context, 0U) <= 0) {
        status = EMASTER_CONTROL_SESSION_OP_NOT_REACHED;
        return status;
    }
    /*
     * P11.3：进 OP 之后还有三件事要办——读回 ESC 看门狗寄存器（P8.4）、用 OP 首个
     * 有效反馈建立保持目标（prepare_op_position）、启动 SDO 观测线程（P4.3）。
     *
     * 这三件事原先整块排在 OP 请求循环之后。那一段期间一帧过程数据都不发，实测让
     * 周期线程连续占核 852 µs：它越过一个周期边界，被周期时钟判成截止超时，再由
     * recover 把下一拍钉回节拍网格，代价是赔掉接近一整个周期。结果是每次成功会话
     * 恰好一次截止期错失、落点固定在周期循环的第一拍、那一拍帧距正好两个节拍点。
     *
     * 改法是把这三件事切碎塞进 OP 请求循环本身：每轮照常交换一帧（也就照常发一帧），
     * 之后最多做一个总线上可见的动作。分工是
     *   看门狗读   每轮一个轴（两次 FPRD），轴数决定要几轮；
     *   起点       纯计算，不走总线，一轮；
     *   观测线程   一轮。
     * 进 OP 之前的那些轮什么都不做，交换与状态读与改动前逐字一致。
     *
     * 顺序与改动前相同：看门狗 → 起点 → 置状态 → 起线程。置状态放在起点之后，
     * 是因为客户端一看到 OPERATIONAL 就可能开始发目标，而目标要靠起点才算得出来。
     */
    {
        size_t watchdog_axis = 0U;
        unsigned watchdog_attempt = 0U;
        /* 没有轴时这一片无事可做，直接算完成，免得去索引不存在的轴。 */
        bool watchdog_done = session->plan->axis_count == 0U;
        bool position_done = false;
        bool observer_done = false;
        bool handover_done = false;

        for (uint64_t transition_cycle = 0U; transition_cycle < session->op_transition_cycles;
             ++transition_cycle) {
            int bus_state;
            struct timespec slice_start;
            bool slice_start_valid;

            status = emaster_soem_session_exchange(session, EMASTER_AUDIT_PHASE_OPERATION_REQUEST);
            if (status != EMASTER_CONTROL_SESSION_OK) {
                return status;
            }
            bus_state = ecx_readstate(&session->context);
            if (any_slave_state_error(&session->context)) {
                /*
                 * 进 OP 之前出错与改动前一致：不再继续。进 OP 之后出错是交接期间
                 * 从站掉出，同样不该接着往下走——那两件事由下面的 handover_done
                 * 判断收口。
                 */
                break;
            }
            if (bus_state != EC_STATE_OPERATIONAL) {
                /*
                 * 已经到过 OP 又掉回去：交接期间从站退出。不在这里 break 就会白
                 * 转掉剩下的几千轮（每轮 1 ms）才失败，而终局是同一个——下面的
                 * handover_done 判断会把会话判成没起来。
                 */
                if (session->report->op_reached) {
                    break;
                }
                continue;
            }
            session->report->op_reached = true;
            slice_start_valid = clock_gettime(CLOCK_MONOTONIC, &slice_start) == 0;
            ++session->report->handover_exchanges;

            if (!watchdog_done) {
                /*
                 * 额度取自本次交换刚写进报告的收包超时，与周期内诊断读同一口径
                 * ——那条口径已经证明过"一个轴多花这么多，尾部仍 ≤ 一个周期"。
                 * 一次只读一个轴：两个 FPRD 的额度加起来正好是每轴额度。
                 *
                 * 读不成就在下一轮重试同一个轴。额度是"周期还养得起多少"，不是
                 * "FPRD 实际上要多久"：健康值实测 85–150 µs，与额度同量级，一次
                 * 读不成是常态。重试把"额度紧"从丢数据变成多花几个周期，而多花
                 * 几个周期在这里没有代价——本来就在等进 OP。
                 */
                if (read_esc_watchdog_register_step(
                        session, watchdog_axis,
                        (int)emaster_soem_session_fprd_budget_us(
                            session, (int)session->report->frame_timeout_us)) ||
                    ++watchdog_attempt >= EMASTER_HANDOVER_WATCHDOG_ATTEMPTS) {
                    ++watchdog_axis;
                    watchdog_attempt = 0U;
                    if (watchdog_axis >= session->plan->axis_count) {
                        watchdog_done = true;
                    }
                }
                if (slice_start_valid) {
                    uint64_t elapsed_ns = handover_slice_elapsed_ns(&slice_start);

                    if (elapsed_ns > session->report->handover_watchdog_read_max_ns) {
                        session->report->handover_watchdog_read_max_ns = elapsed_ns;
                    }
                    if (elapsed_ns > session->report->handover_max_slice_ns) {
                        session->report->handover_max_slice_ns = elapsed_ns;
                    }
                }
                continue;
            }
            if (!position_done) {
                status = prepare_op_position(session);
                if (status != EMASTER_CONTROL_SESSION_OK) {
                    return status;
                }
                position_done = true;
                if (slice_start_valid) {
                    session->report->handover_position_prepare_ns =
                        handover_slice_elapsed_ns(&slice_start);
                    if (session->report->handover_position_prepare_ns >
                        session->report->handover_max_slice_ns) {
                        session->report->handover_max_slice_ns =
                            session->report->handover_position_prepare_ns;
                    }
                }
                continue;
            }
            if (!observer_done) {
                emaster_soem_session_set_state(session, EMASTER_CONTROL_STATE_OPERATIONAL,
                                               EMASTER_CONTROL_SESSION_OK);
                /*
                 * 进入 OP 后必须持续发送周期过程数据。同步 SDO 会占用多个周期，可能使
                 * DC-Sync0 从站判定 SM2 输出事件丢失；模式显示直接使用已映射的 TxPDO，
                 * 完整 SDO 诊断放在安全停机之后执行。
                 */
                if (!emaster_soem_session_start_observer(session)) {
                    fprintf(stderr, "[P4.3] 警告：SDO 观测线程启动失败\n");
                }
                observer_done = true;
                if (slice_start_valid) {
                    session->report->handover_observer_start_ns =
                        handover_slice_elapsed_ns(&slice_start);
                    if (session->report->handover_observer_start_ns >
                        session->report->handover_max_slice_ns) {
                        session->report->handover_max_slice_ns =
                            session->report->handover_observer_start_ns;
                    }
                }
                handover_done = true;
                break;
            }
        }
        /*
         * 交接期间的最后一拍只记账，不写进 frame_interval 系列：那个系列量的是
         * 相邻两次发帧的间隔，由 exchange 自己维护，这里插一脚只会把它的语义弄脏。
         * 要看"交接有没有留下缺口"，读 first_frame_interval_gap_exchange 与
         * frame_interval_gap_count 即可——它们就在这个交换号之后。
         */
        session->report->handover_last_exchange = session->exchange;
        session->report->handover_sliced = handover_done;

        if (!session->report->op_reached) {
            ecx_readstate(&session->context);
            return EMASTER_CONTROL_SESSION_OP_NOT_REACHED;
        }
        /*
         * 交接没走完就不再往下走：进入周期循环的前提是起点已经建立（目标位置必须
         * 来自 OP 首个有效反馈，不是 SAFE-OP 的位置），而且观测线程已经起来。退回
         * 旧的整块做法没有意义——旧做法正是那个会漏一帧的；带着半截起点进周期循环
         * 则更糟。报告里 handover_sliced=false 是这条路径走到的凭据。
         */
        if (!handover_done) {
            return EMASTER_CONTROL_SESSION_OP_NOT_REACHED;
        }
    }

    /*
     * 归因基线：交接完成、进入周期循环之前采一次各从站的错误计数。
     * 不能放在 OP 刚到达那一刻（会干扰 handover，实测主站因此进不了 OP），
     * 也不能放在错误拍上（会触发内核 RT 限流并崩溃）。
     */
    emaster_soem_session_wkc_baseline_capture(session);

    return EMASTER_CONTROL_SESSION_OK;
}

/*
 * 运行时切换运动配置：从当前位置重新初始化运动轨迹。
 * 前提：会话已进入 OPERATIONAL 状态，当前无 fault_latched。
 * 仅支持轨迹类型切换和参数更新，不支持更改轴数量或模式。
 */
emaster_control_session_status_t emaster_soem_session_switch_motion(
    emaster_soem_session_t *session,
    const emaster_motion_profile_t *new_profile)
{
    size_t axis_index;

    /* 验证基本参数 */
    if (session == NULL || new_profile == NULL) {
        return EMASTER_CONTROL_SESSION_MOTION_INVALID;
    }

    /* 验证新配置的轴数量与当前会话匹配 */
    if (new_profile->axis_count != session->plan->axis_count) {
        return EMASTER_CONTROL_SESSION_MOTION_INVALID;
    }

    /* 清除旧运动状态标志 */
    session->motion_prepared = false;
    session->velocity_motion_prepared = false;
    session->report->motion_started = false;
    session->report->motion_completed = false;

    /* 使用当前反馈位置作为新运动的起点 */
    for (axis_index = 0U; axis_index < session->plan->axis_count; ++axis_index) {
        session->target_positions[axis_index] =
            session->axes[axis_index].actual_position;
    }

    /* 更新轴配置指针数组指向新配置的轴 */
    for (axis_index = 0U; axis_index < new_profile->axis_count; ++axis_index) {
        session->motion_axis_configs[axis_index] = &new_profile->axes[axis_index];
    }

    /* 根据新轨迹类型初始化运动 */
    if (new_profile->trajectory == EMASTER_MOTION_TRAJECTORY_RELATIVE_LINEAR_POSITION) {
        emaster_relative_motion_status_t motion_status = emaster_relative_motion_init(
            new_profile, session->motion_axis_configs, session->motion_scales,
            session->target_positions, session->plan->axis_count,
            session->plan->cycle_ns, session->motion_axes, &session->motion);

        if (motion_status != EMASTER_RELATIVE_MOTION_ACTIVE) {
            return EMASTER_CONTROL_SESSION_MOTION_INVALID;
        }

        /* 检查软限位 */
        for (axis_index = 0U; axis_index < session->plan->axis_count; ++axis_index) {
            if (!emaster_relative_motion_axis_within_software_limits(
                    &session->motion_axes[axis_index],
                    session->axes[axis_index].software_position_limit_min,
                    session->axes[axis_index].software_position_limit_max)) {
                return EMASTER_CONTROL_SESSION_MOTION_INVALID;
            }
            session->axes[axis_index].motion_final_position =
                session->motion_axes[axis_index].final_position;
            session->axes[axis_index].max_following_error_counts =
                session->motion_axes[axis_index].max_following_error_counts;
        }

        session->motion_prepared = true;
    }
    else if (new_profile->trajectory == EMASTER_MOTION_TRAJECTORY_CONSTANT_VELOCITY) {
        if (!emaster_velocity_motion_init(
                new_profile, session->motion_axis_configs, session->motion_scales,
                session->plan->axis_count, session->plan->cycle_ns,
                session->velocity_axes, &session->velocity_motion)) {
            return EMASTER_CONTROL_SESSION_MOTION_INVALID;
        }

        for (axis_index = 0U; axis_index < session->plan->axis_count; ++axis_index) {
            session->axes[axis_index].max_following_error_counts =
                session->velocity_axes[axis_index].max_velocity_error;
        }

        session->velocity_motion_prepared = true;
    }
    else {
        return EMASTER_CONTROL_SESSION_MOTION_INVALID;
    }

    return EMASTER_CONTROL_SESSION_OK;
}
