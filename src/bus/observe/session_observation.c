#define _POSIX_C_SOURCE 200809L

#include "session_internal.h"

#include "emaster/bus/command_socket_path.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * 观测通道的发布侧。
 *
 * 这个文件存在的意义是把"周期线程为了观测要多做的事"限制在一处、且只有一件事：
 * 组一帧、调一次 emaster_observation_ring_publish()。环形缓冲本身的不变式（读者
 * 不会撕裂、不会阻塞写者）由 src/observation/ 负责，并由 apps/observation_selftest
 * 在无硬件条件下证明；这里只负责把会话里的值搬进帧，并如实记录搬一次要多久。
 *
 * 开关关闭时整条路径只有一次指针判空，没有时钟调用、没有组帧。
 */

/*
 * 单次发布的耗时预算是周期的百分之一：1 ms 周期即 10 µs。
 *
 * 用除数而不是写死纳秒：预算要与周期同比例伸缩，换个周期就得跟着变。报告里把算出来
 * 的 publish_budget_ns 一起写出，判据才不会随配置漂移。
 */
#define EMASTER_OBSERVATION_PUBLISH_BUDGET_DIVISOR UINT64_C(100)

static uint64_t observation_monotonic_ns(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    {
        return 0U;
    }
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
}

/*
 * 从一个可选的 TxPDO 字段取 int32 反馈。
 *
 * ordinal 为 SIZE_MAX 表示这套 PDO 映射里根本没有这个字段。这不是错误，是部署属性：
 * 固定 PDO 集合只映射 6041h/6064h，动态集合才额外带 606Ch/6077h。返回 false 时调用者
 * 置 UNAVAILABLE 标志，让"不提供"和"值为 0"在消费者那边保持可区分。
 *
 * 超出 int32 的值也按"不可用"处理而不是钳位：钳位会静默改变数值语义，而这个通道的
 * 全部价值就在于消费者能判断它拿到的东西可不可信。实时路径上不做这种仲裁。
 */
static bool observation_tx_value_i32(const emaster_cia_process_image_t *image,
                                     size_t ordinal,
                                     int32_t *out_value)
{
    int64_t value;

    if (ordinal == SIZE_MAX || ordinal >= image->tx_field_count)
    {
        return false;
    }
    if (image->tx_values[ordinal].kind != EMASTER_PDO_CODEC_VALUE_SIGNED)
    {
        return false;
    }
    value = image->tx_values[ordinal].value.signed_value;
    if (value < INT32_MIN || value > INT32_MAX)
    {
        return false;
    }
    *out_value = (int32_t)value;
    return true;
}

/*
 * 帧级标志。
 *
 * WKC 是否相符只有整组一个数（EtherCAT 的返回工作计数是整段数据报的，不区分从站），
 * 因此它的结论只能是整帧级的。
 */
static uint32_t observation_frame_flags(const emaster_soem_session_t *session)
{
    uint32_t flags = 0U;

    if (session->report->actual_wkc <= 0)
    {
        flags |= (uint32_t)EMASTER_OBSERVATION_FRAME_FLAG_WHOLE_FRAME_MISSING;
    }
    else if (session->report->actual_wkc != (int32_t)session->report->expected_wkc)
    {
        flags |= (uint32_t)EMASTER_OBSERVATION_FRAME_FLAG_WKC_MISMATCH;
    }

    /*
     * 跳拍判定：与上一**发布**帧比。截止恢复的 continue 不发帧，于是下一帧的 cycle
     * 增量为 2 而不是 1，这里如实标出来。用发布帧而不是"上一拍"作基准，是因为消费
     * 者看到的就是发布帧序列——它问"我手里这两帧之间断没断"。
     */
    if (session->observation_last_cycle_valid &&
        session->exchange > session->observation_last_cycle + UINT64_C(1))
    {
        flags |= (uint32_t)EMASTER_OBSERVATION_FRAME_FLAG_CYCLE_GAP;
    }
    return flags;
}

/*
 * 组一个轴。
 *
 * WKC 标志在这里也跟着帧级走：工作计数短了但短在哪一无从得知，于是把整帧所有轴都
 * 标成不可信，而不是猜"大概是最后一个"。宁可多标，不可少标——策略据此拒绝动作，
 * 多标只是少用一拍数据，少标是拿可疑数据去驱动电机。
 */
static void observation_fill_axis(const emaster_soem_session_t *session,
                                  uint16_t axis_index,
                                  uint32_t frame_flags,
                                  emaster_observation_axis_t *out_axis)
{
    const emaster_control_session_axis_result_t *axis = &session->axes[axis_index];
    const emaster_cia_process_image_t *image = &session->images[axis_index];
    uint32_t flags = 0U;

    if (!axis->input_decoded)
    {
        flags |= (uint32_t)EMASTER_OBSERVATION_AXIS_FLAG_DECODE_INCOMPLETE;
    }
    if (axis->fault_isolated)
    {
        flags |= (uint32_t)EMASTER_OBSERVATION_AXIS_FLAG_ISOLATED;
    }
    if ((frame_flags & (uint32_t)EMASTER_OBSERVATION_FRAME_FLAG_WKC_MISMATCH) != 0U)
    {
        flags |= (uint32_t)EMASTER_OBSERVATION_AXIS_FLAG_WKC_MISMATCH;
    }
    if ((frame_flags & (uint32_t)EMASTER_OBSERVATION_FRAME_FLAG_WHOLE_FRAME_MISSING) != 0U)
    {
        flags |= (uint32_t)EMASTER_OBSERVATION_AXIS_FLAG_WHOLE_FRAME_MISSING;
    }

    out_axis->actual_position = axis->actual_position;
    out_axis->target_position = axis->target_position;
    out_axis->status_word = axis->status_word;
    out_axis->control_word = axis->control_word;
    out_axis->actual_velocity = 0;
    out_axis->actual_torque = 0;
    if (!observation_tx_value_i32(image, image->tx_actual_velocity_ordinal,
                                  &out_axis->actual_velocity))
    {
        flags |= (uint32_t)EMASTER_OBSERVATION_AXIS_FLAG_VELOCITY_UNAVAILABLE;
    }
    if (!observation_tx_value_i32(image, image->tx_actual_torque_ordinal,
                                  &out_axis->actual_torque))
    {
        flags |= (uint32_t)EMASTER_OBSERVATION_AXIS_FLAG_TORQUE_UNAVAILABLE;
    }
    out_axis->flags = flags;
}

/* 传感器样本读取器：定义在本文件末尾，服务器创建处要用到它。 */
static void observation_read_sensor_sample(
    void *context, emaster_observation_wire_sensor_sample_t *out);

bool emaster_soem_session_observation_open(emaster_soem_session_t *session)
{
    if (session == NULL || session->observation_ring != NULL)
    {
        return session != NULL;
    }
    /*
     * 默认开：观测通道是产品的一部分，不是实验开关。要关就显式写
     * EMASTER_OBSERVATION=0——主站据此连缓冲都不分配，关掉的那条路径与加装之前一致。
     */
    if (emaster_soem_env_flag_disabled("EMASTER_OBSERVATION"))
    {
        return false;
    }
    session->observation_ring = calloc(1U, sizeof(*session->observation_ring));
    if (session->observation_ring == NULL)
    {
        /* 观测是旁路：分配失败只意味着没有观测，不意味着控制不能跑。 */
        return false;
    }
    emaster_observation_ring_init(session->observation_ring);
    session->report->observation.enabled = true;
    session->report->observation.ring_capacity = (uint32_t)EMASTER_OBSERVATION_RING_CAPACITY;
    session->report->observation.publish_budget_ns =
        (uint64_t)session->plan->cycle_ns / EMASTER_OBSERVATION_PUBLISH_BUDGET_DIVISOR;

    /*
     * 运输层。路径只从 emaster_observation_socket_path() 来——会话是唯一的建立点，
     * 这里再拼一次路径就会重演命令通道那两个服务器互相 unlink 的旧错。
     *
     * 建不起来不影响控制：观测缓冲照常发布，只是没有客户端能读到。
     */
    {
        char socket_path[EMASTER_SOCKET_PATH_CAPACITY];
        emaster_observation_info_t info;
        uint16_t axis_count = (uint16_t)session->plan->axis_count;

        /* 帧的轴数上限与环形缓冲一致；超出的轴在线上就不存在，这里不假装有。 */
        if (axis_count > (uint16_t)EMASTER_OBSERVATION_MAX_AXES)
        {
            axis_count = (uint16_t)EMASTER_OBSERVATION_MAX_AXES;
        }
        /*
         * 观测通道按"有轴或有传感器"开：纯传感器会话同样需要它发布样本，
         * 否则 SENSOR 动词没有承载通道。
         */
        if ((axis_count > 0U || session->plan->sensor_count > 0U) &&
            emaster_observation_socket_path(session->plan->deployment->deployment_id,
                                            socket_path, sizeof(socket_path)))
        {
            memset(&info, 0, sizeof(info));
            (void)snprintf(info.deployment_id, sizeof(info.deployment_id), "%s",
                           session->plan->deployment->deployment_id);
            (void)snprintf(info.interface_name, sizeof(info.interface_name), "%s",
                           session->plan->deployment->ethercat_interface);
            info.axis_count = axis_count;
            /*
             * 每周期一枚观测帧（cycle 每拍 +1），所以增量语义是 1。将来若引入抽帧
             * 部署，这里就是那个常量的来源；在那之前不虚构一个可配项。
             */
            info.stride = 1U;
            info.ring_capacity = (uint32_t)EMASTER_OBSERVATION_RING_CAPACITY;
            session->observation_server = emaster_observation_server_create(
                socket_path, session->observation_ring, &info);
            if (session->observation_server != NULL)
            {
                /* 把"SENSOR 取哪份快照"接上；不接则 SENSOR 只回空样本。 */
                emaster_observation_server_set_sensor_reader(
                    session->observation_server, observation_read_sensor_sample, session);
                fprintf(stdout, "观测通道已启动：%s（只读，%u 轴，%u 槽）\n", socket_path,
                        (unsigned)axis_count, (unsigned)EMASTER_OBSERVATION_RING_CAPACITY);
                (void)fflush(stdout);
            }
            else
            {
                /*
                 * 建不起来不影响控制，但必须留痕：否则客户端连不上时，现场只能
                 * 猜是路径错、权限错还是没有通道。
                 */
                fprintf(stderr, "观测通道未建立：%s 绑定失败（控制不受影响）\n",
                        socket_path);
            }
        }
    }
    return true;
}

void emaster_soem_session_observation_flush_slow(emaster_soem_session_t *session)
{
    emaster_observation_slow_state_t state;
    size_t axis_index;

    if (session == NULL || session->plan == NULL)
    {
        return;
    }
    /*
     * 读不到就什么都不写，而不是写一份零。快照的读者只有两次机会，而这里的调用者
     * 是刚 join 完的单线程——读不到意味着观测线程一次都没发布过（例如设备配置里
     * 没有遥测清单）。那时 session->axes[] 里的字段本来就是 0，保持不变即可，
     * 用零去覆盖只会把"从来没读过"和"读到的是零"混成一件事。
     *
     * 这一条早退也是 slow_telemetry_read 恒 false 的那条路径：标志与值一起不动，
     * 于是报告里那几个 0 旁边写着"没读到"，与"读到 0"仍然分得开。
     */
    if (!emaster_observation_slow_read(&session->observation_slow, &state))
    {
        return;
    }

    /*
     * 时间坐标只取一次：这一轮回填里所有轴的年龄都以它为准，逐轴各取一次只会把
     * 几微秒的取样顺序差混进年龄里。
     */
    const uint64_t now_ns = observation_monotonic_ns();

    for (axis_index = 0U; axis_index < session->plan->axis_count; ++axis_index)
    {
        emaster_control_session_axis_result_t *axis;
        uint64_t age_ns = 0U;
        uint64_t error_code_age_ns = 0U;
        uint64_t readback_age_ns = 0U;
        uint64_t field_age_ns = 0U;

        if (axis_index >= (size_t)EMASTER_OBSERVATION_MAX_AXES ||
            axis_index >= (size_t)state.axis_count)
        {
            /*
             * 快照的轴数在发布时按上限截断过。截断之外的轴没有慢速数据可回填——
             * 与它们没有被读过的旧行为一致，只是现在这件事是显式的。
             */
            break;
        }
        axis = &session->axes[axis_index];
        /*
         * 判据是"读到过没有"，不是"最后一轮读到没有"。停机信号落在一轮中途时，
         * 最后一轮可能只读到前几轴就被截断，而值从上一轮起就留在快照里——拿 valid
         * 当判据会把那几个轴印成 0，那是把"没读到"伪装成"读到 0"（P11.8）。
         * 换判据之后，读到的轴带上"多久以前读到的"；从没读到过的轴不给值，也不给
         * 年龄，由 slow_telemetry_read 标志说明这几列的 0 不是读数。
         */
        axis->slow_telemetry_read =
            emaster_observation_slow_axis_age(&state, (uint32_t)axis_index, now_ns, &age_ns);
        axis->slow_telemetry_age_ns = age_ns;
        /*
         * 逐字段判可用性。轴级标志只回答"这一轴至少有一条读到过"；四列各有一个
         * 时间戳，于是"设备没声明这一条"与"这一条这一轮超时"都能如实印成 na，
         * 而不是拿轴级标志把残留的 0 说成读数。
         */
        axis->actual_current_read = emaster_observation_slow_field_age(
            &state, (uint32_t)axis_index, EMASTER_SLOW_FIELD_ACTUAL_CURRENT, now_ns,
            &field_age_ns);
        if (axis->actual_current_read)
        {
            axis->actual_current = (int16_t)state.axes[axis_index].actual_current;
        }
        axis->dc_link_voltage_read = emaster_observation_slow_field_age(
            &state, (uint32_t)axis_index, EMASTER_SLOW_FIELD_BUS_VOLTAGE, now_ns,
            &field_age_ns);
        if (axis->dc_link_voltage_read)
        {
            axis->dc_link_voltage = (uint32_t)state.axes[axis_index].dc_link_voltage;
        }
        axis->mosfet_temperature_read = emaster_observation_slow_field_age(
            &state, (uint32_t)axis_index, EMASTER_SLOW_FIELD_MOSFET_TEMPERATURE, now_ns,
            &field_age_ns);
        if (axis->mosfet_temperature_read)
        {
            axis->mosfet_temperature = (int16_t)state.axes[axis_index].mosfet_temperature;
        }
        axis->motor_temperature_read = emaster_observation_slow_field_age(
            &state, (uint32_t)axis_index, EMASTER_SLOW_FIELD_MOTOR_TEMPERATURE, now_ns,
            &field_age_ns);
        if (axis->motor_temperature_read)
        {
            axis->motor_temperature = (int16_t)state.axes[axis_index].motor_temperature;
        }
        if (emaster_observation_slow_field_age(&state, (uint32_t)axis_index,
                                               EMASTER_SLOW_FIELD_MOTOR_SPEED, now_ns,
                                               &field_age_ns))
        {
            axis->actual_velocity = state.axes[axis_index].motor_speed;
        }
        if (emaster_observation_slow_field_age(&state, (uint32_t)axis_index,
                                               EMASTER_SLOW_FIELD_SPEED_COMMAND, now_ns,
                                               &field_age_ns))
        {
            axis->target_velocity = state.axes[axis_index].speed_command;
        }
        /*
         * 603F 也回填，但**只在停机诊断没有给出更新值时**才有意义——而那个诊断
         * 跑在本函数之后（停机序言之后），它会覆盖这里。顺序是刻意的：先落一个
         * "运行期最后看到的值"，再让停机快照去盖。
         */
        if (axis->slow_telemetry_read && state.axes[axis_index].error_code != 0U)
        {
            axis->drive_diagnostic.cia402_error_code = state.axes[axis_index].error_code;
        }
        /*
         * P12.17: 运行期的 603F 另存一份，**在 slow_telemetry_read 之外**。
         *
         * 上面那份 drive_diagnostic 会被停机诊断覆盖，所以它回答的是"停机那一刻
         * 驱动器报什么"。而"运行期有没有报过错"要看这里——P12.17 那份报告里三根轴
         * 已经是 CiA402 Fault 而 AL 侧 status_code 全是 0，那么运行期 603F 里有没有
         * 东西，就是下一个该问的问题。
         *
         * 判据用**字段级**的 age，不用轴级的 slow_telemetry_read：两者在"温度读到了、
         * 错误码这一轮超时"时答案不同，而那种情况下用轴级标志会把快照里残留的
         * 0x0000 当成"运行期读到的 0x0000"印出去——正是 P11.8 那个形状。
         */
        axis->runtime_error_code_read = emaster_observation_slow_axis_error_code_age(
            &state, (uint32_t)axis_index, now_ns, &error_code_age_ns);
        if (axis->runtime_error_code_read)
        {
            axis->runtime_error_code = state.axes[axis_index].error_code;
            axis->runtime_error_code_age_ns = error_code_age_ns;
        }

        /*
         * P12.41: 0x607A 的读回，同样**在 slow_telemetry_read 之外**、同样用字段级年龄。
         *
         * 不能用轴级标志：温度读到、607A 这一轮超时是常事，那时轴级标志为真，快照里
         * 残留的旧值就会被印成"驱动器现在持有的目标"，而那正是要下"目标没送到驱动器"
         * 这个结论的那一列——把读失败印成结论，比印成空白危险得多。
         */
        axis->target_position_readback_read =
            emaster_observation_slow_axis_target_position_age(&state, (uint32_t)axis_index,
                                                              now_ns, &readback_age_ns);
        if (axis->target_position_readback_read)
        {
            axis->target_position_readback = state.axes[axis_index].target_position_readback;
            axis->target_position_readback_age_ns = readback_age_ns;
        }
    }
}

void emaster_soem_session_observation_close(emaster_soem_session_t *session)
{
    if (session == NULL)
    {
        return;
    }
    /*
     * 顺序是硬约束：服务器的监听线程一直读着环形缓冲，必须先把它停掉、join 掉，
     * 才能释放缓冲。反过来的话，客户端在停机前后一次 DUMP 就会读到已释放的内存。
     * 而**不**把这一步放进停机序言：那条线程是纯只读的，join 一个线程会让序言多等
     * 一个 poll 周期——正是前面花大力气消掉的那类缺口。
     */
    emaster_observation_server_destroy(session->observation_server);
    session->observation_server = NULL;
    free(session->observation_ring);
    session->observation_ring = NULL;
    session->observation_last_cycle_valid = false;
    session->observation_last_cycle = 0U;
}

void emaster_soem_session_observation_publish(emaster_soem_session_t *session,
                                              uint64_t now_ns,
                                              uint64_t deadline_ns)
{
    emaster_observation_frame_t frame;
    emaster_observation_report_t *stats;
    uint64_t start_ns;
    uint64_t elapsed_ns;
    uint32_t flags;
    uint16_t axis_index;

    if (session == NULL || session->observation_ring == NULL)
    {
        return;
    }

    /*
     * 计时从函数入口开始，覆盖组帧与发布两者——这才是周期线程为观测多付的全部代价。
     * 只量 ring_publish() 会把 4 个轴的组帧开销藏起来，而那正是本函数新增的成本。
     */
    start_ns = observation_monotonic_ns();

    flags = observation_frame_flags(session);
    emaster_observation_frame_clear(&frame, (uint16_t)session->plan->axis_count);
    frame.cycle = session->exchange;
    frame.monotonic_ns = now_ns;
    frame.deadline_ns = deadline_ns;
    frame.frame_interval_ns = session->frame_interval_ns;
    frame.wkc = (int32_t)session->report->actual_wkc;
    frame.flags = flags;
    for (axis_index = 0U; axis_index < (uint16_t)session->plan->axis_count; ++axis_index)
    {
        observation_fill_axis(session, axis_index, flags, &frame.axes[axis_index]);
    }

    emaster_observation_ring_publish(session->observation_ring, &frame);

    /*
     * 传感器样本与轴帧同一拍、同一时间戳。传感器只有输入段，没有目标；这里只
     * 复制原始字节，不在实时路径上做任何解析（解析属于消费端，且各型号字段不同）。
     */
    if (session->plan->sensor_count > 0U) {
        emaster_observation_wire_sensor_sample_t *sample = &session->sensor_sample;
        size_t sensor_index;

        session->sensor_sample_seq += 1U; /* 奇数：正在写 */
        sample->publish_index = session->report->observation.published_frames;
        sample->cycle = session->exchange;
        sample->monotonic_ns = now_ns;
        sample->sensor_count = 0U;
        for (sensor_index = 0U;
             sensor_index < session->plan->sensor_count &&
             sensor_index < EMASTER_OBSERVATION_WIRE_MAX_SENSORS; ++sensor_index) {
            emaster_control_session_sensor_result_t *result =
                &session->sensors[sensor_index];
            emaster_observation_wire_sensor_t *entry = &sample->sensors[sensor_index];

            entry->position = result->position;
            entry->bytes = 0U;
            entry->flags = EMASTER_OBSERVATION_WIRE_SENSOR_FLAG_MISSING;
            if (result->process_map_match &&
                result->input_bytes <= EMASTER_OBSERVATION_WIRE_SENSOR_PAYLOAD_MAX &&
                session->io_map != NULL) {
                memcpy(entry->payload, session->io_map + result->input_offset_bytes,
                       (size_t)result->input_bytes);
                entry->bytes = (uint16_t)result->input_bytes;
                entry->flags = EMASTER_OBSERVATION_WIRE_SENSOR_FLAG_VALID;
                /*
                 * 新鲜度：设备可能连续两次交换给出同一个样本（厂商文档明确写过）。
                 * 时标没变就标 STALE，并在报告里计数——"看起来是 1 kHz、其实一半
                 * 是重复值"这种情况，只有这个标志能让消费端看出来。
                 */
                if (result->payload_timestamp_offset >= 0 &&
                    (size_t)result->payload_timestamp_offset + 4U <= entry->bytes) {
                    const uint8_t *timestamp_bytes =
                        entry->payload + (size_t)result->payload_timestamp_offset;
                    const uint32_t timestamp =
                        (uint32_t)timestamp_bytes[0] |
                        ((uint32_t)timestamp_bytes[1] << 8U) |
                        ((uint32_t)timestamp_bytes[2] << 16U) |
                        ((uint32_t)timestamp_bytes[3] << 24U);

                    if (result->has_payload_timestamp &&
                        timestamp == result->last_payload_timestamp) {
                        entry->flags |= EMASTER_OBSERVATION_WIRE_SENSOR_FLAG_STALE;
                        if (result->stale_sample_count != UINT64_MAX) {
                            ++result->stale_sample_count;
                        }
                        if (sensor_index < session->report->sensor_count) {
                            session->report->sensors[sensor_index].stale_sample_count =
                                result->stale_sample_count;
                        }
                    }
                    result->last_payload_timestamp = timestamp;
                    result->has_payload_timestamp = true;
                }
            }
            sample->sensor_count = (uint16_t)(sensor_index + 1U);
        }
        session->sensor_sample_seq += 1U; /* 偶数：写完 */
    }

    session->observation_last_cycle = session->exchange;
    session->observation_last_cycle_valid = true;

    stats = &session->report->observation;
    if (stats->published_frames == 0U)
    {
        stats->first_publish_exchange = session->exchange;
    }
    if (stats->published_frames != UINT64_MAX)
    {
        ++stats->published_frames;
    }
    elapsed_ns = observation_monotonic_ns() - start_ns;
    if (elapsed_ns > stats->publish_max_ns)
    {
        stats->publish_max_ns = elapsed_ns;
        stats->publish_max_exchange = session->exchange;
    }
    if (stats->publish_budget_ns != 0U && elapsed_ns > stats->publish_budget_ns &&
        stats->publish_over_budget_count != UINT64_MAX)
    {
        ++stats->publish_over_budget_count;
    }
}

/*
 * 读一份最新的传感器样本。周期线程写、监听线程读，用版本号（seqlock）避撕裂：
 * 样本有几百字节，不加保护会读到半新半旧的状态。
 *
 * 重试上限 8 次：周期 1 ms、读一次几百纳秒，正常一两次就稳定。连续失败说明
 * 周期线程在疯狂重写，这种情况下回一份"全缺失"比回撕裂数据安全。
 */
static void observation_read_sensor_sample(
    void *context, emaster_observation_wire_sensor_sample_t *out)
{
    emaster_soem_session_t *session = (emaster_soem_session_t *)context;
    uint32_t before;
    uint32_t after;
    int attempts = 0;

    if (session == NULL || out == NULL)
    {
        return;
    }
    do {
        before = atomic_load_explicit(&session->sensor_sample_seq, memory_order_acquire);
        *out = session->sensor_sample;
        /* acquire 屏障挡住"把样本复制挪到第二次读之后"的编译器重排。 */
        atomic_thread_fence(memory_order_acquire);
        after = atomic_load_explicit(&session->sensor_sample_seq, memory_order_relaxed);
        ++attempts;
    } while (((before & 1U) != 0U || before != after) && attempts < 8);
    if ((before & 1U) != 0U || before != after) {
        memset(out, 0, sizeof(*out));
    }
}