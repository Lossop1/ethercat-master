#include "console.h"
#include "emaster/messages.h"

#include <stdio.h>

/*
 * 收尾摘要全部走 stderr。
 *
 * 主站在 stdout 上一个字节的机器可读数据都没有：报告写文件，观测帧走套接字，退出码
 * 表示成败。stdout 上原先那份摘要是人读的，按"stdout 只放数据"的口径就不该留在那里。
 * 重定向到文件的用法（`emaster-master > out.txt`）因此不会再收到一屏人话。
 *
 * 成功与失败都走 stderr，不再按成败分流：分流过的那种约定让"哪条流是数据"取决于
 * 退出码，管道拿到的内容不稳定。成败由退出码和报告里的 status 表示。
 */

static const char *session_status_text(emaster_control_session_status_t status) {
    switch (status) {
    case EMASTER_CONTROL_SESSION_SDO_WRITE_FAILED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_SDO_WRITE_FAILED);
    case EMASTER_CONTROL_SESSION_SDO_READBACK_FAILED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_SDO_READBACK_FAILED);
    case EMASTER_CONTROL_SESSION_PROCESS_MAP_FAILED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_PROCESS_MAP_FAILED);
    case EMASTER_CONTROL_SESSION_SAFE_OP_NOT_REACHED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_SAFE_OP_NOT_REACHED);
    case EMASTER_CONTROL_SESSION_OUT_OF_MEMORY:
        return emaster_text(EMASTER_TEXT_PROBE_OUT_OF_MEMORY);
    case EMASTER_CONTROL_SESSION_DC_CONFIG_FAILED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_DC_CONFIG_FAILED);
    case EMASTER_CONTROL_SESSION_SYNC0_CONFIG_FAILED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_SYNC0_CONFIG_FAILED);
    case EMASTER_CONTROL_SESSION_WKC_MISMATCH:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_WKC_MISMATCH);
    case EMASTER_CONTROL_SESSION_OP_NOT_REACHED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_OP_NOT_REACHED);
    case EMASTER_CONTROL_SESSION_FEEDBACK_INVALID:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_FEEDBACK_INVALID);
    case EMASTER_CONTROL_SESSION_CONTROLLER_FAILED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_CONTROLLER_FAILED);
    case EMASTER_CONTROL_SESSION_DRIVE_FAULT:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_DRIVE_FAULT);
    case EMASTER_CONTROL_SESSION_INTERNAL_LIMIT_ACTIVE:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_INTERNAL_LIMIT_ACTIVE);
    case EMASTER_CONTROL_SESSION_MOTION_INVALID:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_MOTION_INVALID);
    case EMASTER_CONTROL_SESSION_FOLLOWING_ERROR:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_FOLLOWING_ERROR);
    case EMASTER_CONTROL_SESSION_CYCLE_WAIT_FAILED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_CYCLE_WAIT_FAILED);
    case EMASTER_CONTROL_SESSION_CYCLE_DEADLINE_MISSED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_CYCLE_DEADLINE_MISSED);
    case EMASTER_CONTROL_SESSION_DC_SYNC_FAILED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_DC_SYNC_FAILED);
    case EMASTER_CONTROL_SESSION_SAFE_STOP_FAILED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_SAFE_STOP_FAILED);
    case EMASTER_CONTROL_SESSION_STOP_UNCONFIRMED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_UNCONFIRMED);
    case EMASTER_CONTROL_SESSION_TARGET_REJECTED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_TARGET_REJECTED);
    case EMASTER_CONTROL_SESSION_HOMING_FAILED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_HOMING_FAILED);
    case EMASTER_CONTROL_SESSION_HOMING_TIMEOUT:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_HOMING_TIMEOUT);
    case EMASTER_CONTROL_SESSION_AUDIT_FAILED:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_AUDIT_FAILED);
    case EMASTER_CONTROL_SESSION_INTERFACE_OPEN_FAILED:
        return emaster_text(EMASTER_TEXT_PROBE_INTERFACE_OPEN_FAILED);
    case EMASTER_CONTROL_SESSION_INTERFACE_NOT_READY:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_INTERFACE_NOT_READY);
    case EMASTER_CONTROL_SESSION_NO_SLAVES:
        return emaster_text(EMASTER_TEXT_PROBE_NO_SLAVES);
    case EMASTER_CONTROL_SESSION_PREOP_NOT_REACHED:
        return emaster_text(EMASTER_TEXT_PROBE_PREOP_NOT_REACHED);
    case EMASTER_CONTROL_SESSION_TOPOLOGY_MISMATCH:
    case EMASTER_CONTROL_SESSION_IDENTITY_MISMATCH:
    case EMASTER_CONTROL_SESSION_PDO_MISMATCH:
        return emaster_text(EMASTER_TEXT_MESSAGE_TOPOLOGY_OR_PDO_MISMATCH);
    case EMASTER_CONTROL_SESSION_RESTORE_INIT_FAILED:
        return emaster_text(EMASTER_TEXT_PROBE_RESTORE_INIT_FAILED);
    case EMASTER_CONTROL_SESSION_INVALID_ARGUMENT:
        return emaster_text(EMASTER_TEXT_PROBE_INVALID_ARGUMENT);
    case EMASTER_CONTROL_SESSION_ALL_AXES_FAULTED:
        return "所有轴故障";
    case EMASTER_CONTROL_SESSION_OK:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_SUCCESS);
    }
    return emaster_text(EMASTER_TEXT_PROBE_UNKNOWN);
}

static const char *result_text(bool value) {
    return emaster_text(value ? EMASTER_TEXT_CONTROL_SESSION_MATCH
                              : EMASTER_TEXT_CONTROL_SESSION_MISMATCH);
}

/*
 * 这一列答的是"谁要求停机"，不是"停没停"。
 *
 * 早先这里印的是 report->stop_requested 的通过/失败：运动方案自然跑完时没有人
 * 请求停机，于是印出"失败"，而同一行的"停用确认"是"通过"。客户看到"失败"会去查
 * 停机链路，实际上一切都好。停没停由紧邻的"停用确认"回答，这里只说来源。
 */
static const char *stop_source_text(const emaster_control_session_report_t *report) {
    switch (report->stop_source) {
    case EMASTER_STOP_SOURCE_NONE:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_STOP_SOURCE_NONE);
    case EMASTER_STOP_SOURCE_APPLICATION:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_STOP_SOURCE_APPLICATION);
    case EMASTER_STOP_SOURCE_COMMAND:
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_STOP_SOURCE_COMMAND);
    }
    return emaster_text(EMASTER_TEXT_CONTROL_SESSION_STOP_SOURCE_UNKNOWN);
}

/*
 * 停用确认不是二值。判据没命中、但轴已经离开运行使能的那一档单独说"未确认"：
 * 它与"失败"的处置相反（一个要查判据档，一个要查总线或驱动器），合成一个词会让
 * 客户对惯常出现的红失去反应，真正危险的那次也就跟着被略过。
 */
static const char *stop_confirmation_text(const emaster_control_session_report_t *report) {
    if (report->safe_state_reached) {
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_MATCH);
    }
    if (report->status == EMASTER_CONTROL_SESSION_STOP_UNCONFIRMED) {
        return emaster_text(EMASTER_TEXT_CONTROL_SESSION_UNCONFIRMED);
    }
    return emaster_text(EMASTER_TEXT_CONTROL_SESSION_MISMATCH);
}

void emaster_master_console_result(const emaster_session_plan_t *plan,
                                   const emaster_control_session_report_t *report, bool published) {
    size_t axis_index;

    for (axis_index = 0U; axis_index < report->axis_count; ++axis_index) {
        const emaster_control_session_axis_result_t *axis = &report->axes[axis_index];
        if (axis_index < plan->axis_count && axis->serial_number_checked &&
            !axis->serial_number_match) {
            char observed[32];

            if (axis->serial_number_read) {
                (void)snprintf(observed, sizeof(observed), "读到的值 0x%08X",
                               (unsigned)axis->actual_serial_number);
            } else {
                (void)snprintf(observed, sizeof(observed), "总线上无可用匹配");
            }
            fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_SERIAL_LINE),
                    (unsigned int)(axis_index + 1U),
                    (unsigned)plan->axes[axis_index].topology_slave->serial_number,
                    observed);
        }
        if (axis->position == 0U) {
            continue;
        }
        fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_AXIS_LINE),
                (unsigned int)axis->position, result_text(axis->identity_match),
                result_text(axis->pdo_match), result_text(axis->process_map_match),
                result_text(axis->output_initialized), result_text(axis->input_decoded),
                result_text(axis->mode_display_match), (int)axis->requested_mode,
                (int)axis->mode_display, (unsigned int)axis->status_word,
                (unsigned int)axis->control_word, (int)axis->initial_actual_position,
                (int)axis->actual_position, (int)axis->target_position,
                result_text(axis->operation_enabled_seen));
        if (report->safe_op_reached) {
            fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_SAFEOP_MODE_LINE),
                    (unsigned int)axis->position, result_text(axis->safeop_mode_display_sdo_read),
                    (int)axis->safeop_mode_display_sdo,
                    (unsigned int)axis->safeop_drive_diagnostic.cia402_error_code,
                    (unsigned int)axis->safeop_drive_diagnostic.error_register,
                    (unsigned long)axis->safeop_drive_diagnostic.extended_servo_error_code,
                    (unsigned long)axis->safeop_drive_diagnostic.servo_error_code,
                    result_text(axis->safeop_drive_diagnostic.read_succeeded));
        }
        if (axis->pdo_device_mapping_adopted) {
            fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_PDO_ADOPTED_LINE),
                    (unsigned int)axis->position,
                    (unsigned int)axis->pdo_device_mapping_difference_count,
                    (unsigned int)axis->pdo_device_mapping_differences[0].mapping_index,
                    (unsigned int)axis->pdo_device_mapping_differences[0].subindex,
                    (unsigned long)axis->pdo_device_mapping_differences[0].declared_descriptor,
                    (unsigned long)axis->pdo_device_mapping_differences[0].device_descriptor);
        }
        if (axis->sm_sync_type_substituted) {
            fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_SM_SYNC_TYPE_LINE),
                    (unsigned int)axis->position, (unsigned int)axis->sm2_sync_type_used,
                    (unsigned int)axis->sm3_sync_type_used);
        }
        if (axis->pdo_assignment_failed_index != 0U) {
            fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_PDO_ASSIGNMENT_LINE),
                    (unsigned int)axis->position, (unsigned int)axis->pdo_assignment_failed_index,
                    (unsigned int)axis->pdo_assignment_failed_subindex,
                    result_text(axis->pdo_assignment_abort_code_available),
                    (unsigned long)axis->pdo_assignment_abort_code);
        }
        if (report->diagnostic_preop_reached) {
            fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_FINAL_MODE_LINE),
                    (unsigned int)axis->position, result_text(axis->mode_command_sdo_read),
                    (int)axis->mode_command_sdo, result_text(axis->mode_display_sdo_read),
                    (int)axis->mode_display_sdo);
            fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_DIAGNOSTIC_LINE),
                    (unsigned int)axis->position,
                    result_text(axis->drive_diagnostic.read_succeeded),
                    (unsigned int)axis->drive_diagnostic.cia402_error_code,
                    (unsigned int)axis->drive_diagnostic.error_register,
                    (unsigned long)axis->drive_diagnostic.extended_servo_error_code,
                    (unsigned long)axis->drive_diagnostic.servo_error_code,
                    result_text(axis->sm2_diagnostic.read_succeeded),
                    (unsigned int)axis->sm2_diagnostic.sm_event_missed,
                    (unsigned int)axis->sm2_diagnostic.cycle_time_too_small,
                    (unsigned int)axis->sm2_diagnostic.shift_time_too_short,
                    result_text(axis->sm2_diagnostic.read_succeeded &&
                                !axis->sm2_diagnostic.sync_error),
                    result_text(axis->sm3_diagnostic.read_succeeded),
                    (unsigned int)axis->sm3_diagnostic.sm_event_missed,
                    (unsigned int)axis->sm3_diagnostic.cycle_time_too_small,
                    (unsigned int)axis->sm3_diagnostic.shift_time_too_short,
                    result_text(axis->sm3_diagnostic.read_succeeded &&
                                !axis->sm3_diagnostic.sync_error));
        }
        fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_SCALE_LINE),
                (unsigned int)axis->position,
                emaster_fact_source_label(axis->position_scale.source),
                (unsigned long)axis->position_scale.encoder_increments,
                (unsigned long)axis->position_scale.encoder_motor_revolutions,
                (unsigned long)axis->position_scale.gear_motor_revolutions,
                (unsigned long)axis->position_scale.gear_shaft_revolutions);
        /*
         * 从站自报的那一笔，只在它和生效值不一致时印。
         *
         * 上面一行说的是"轴按哪个比例动"；驱动器会把减速比报错（台架从站 1 报 6091=28000，
         * 真值 28），此时生效值来自设备档声明，光看上面一行看不出设备报的是什么。操作员
         * 拿工具去读驱动器会读到 28000，心里没底——这一行就是给他对账的。
         * 一致时不印：那是一句重复的话，印出来只是噪声。
         */
        if (axis->device_position_scale.source == EMASTER_FACT_SOURCE_DEVICE &&
            (axis->device_position_scale.encoder_increments !=
                 axis->position_scale.encoder_increments ||
             axis->device_position_scale.encoder_motor_revolutions !=
                 axis->position_scale.encoder_motor_revolutions ||
             axis->device_position_scale.gear_motor_revolutions !=
                 axis->position_scale.gear_motor_revolutions ||
             axis->device_position_scale.gear_shaft_revolutions !=
                 axis->position_scale.gear_shaft_revolutions)) {
            fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_SCALE_DEVICE_LINE),
                    (unsigned int)axis->position,
                    (unsigned long)axis->device_position_scale.encoder_increments,
                    (unsigned long)axis->device_position_scale.encoder_motor_revolutions,
                    (unsigned long)axis->device_position_scale.gear_motor_revolutions,
                    (unsigned long)axis->device_position_scale.gear_shaft_revolutions);
        }
        if (axis->homing_configured) {
            /* 回零没有目标可对比，能给的只有两个时刻和两位状态：主站在第几拍发出
             * bit4、驱动器在第几拍报 bit12，以及有没有报 bit13。 */
            fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_HOMING_LINE),
                    (unsigned int)axis->position,
                    (unsigned long long)axis->homing_start_exchange,
                    (unsigned long long)axis->homing_attained_exchange,
                    result_text(axis->homing_attained), result_text(axis->homing_error),
                    (unsigned int)axis->homing_timeout_ms);
        }
        if (report->motion_completed) {
            fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_MOTION_LINE),
                    (unsigned int)axis->position, result_text(axis->position_scale_match),
                    (int)axis->motion_final_position, (int)axis->motion_completion_actual_position,
                    (long long)axis->motion_actual_delta_counts,
                    (unsigned long long)axis->motion_final_error_counts,
                    result_text(axis->motion_direction_match), (int)axis->target_position,
                    (unsigned long long)axis->max_following_error_counts,
                    (unsigned long long)axis->max_observed_following_error_counts);
        }
    }
    /*
     * 没有 DC 的会话（纯传感器、SM 同步）里 Sync0 根本没启动，汇总行不该写成"失败"：
     * "未配置"与"失败"对现场是两件事，前者不需要查。
     */
    /* 没有轴就没有安全输出可发：这与"发了但失败"是两件事。 */
    const char *safe_output_text =
        plan->axis_count == 0U
            ? emaster_text(EMASTER_TEXT_CONTROL_SESSION_NOT_CONFIGURED)
            : result_text(report->safe_output_sent);
    const char *sync0_text = report->dc_required
                                 ? result_text(report->sync0_disabled)
                                 : emaster_text(EMASTER_TEXT_CONTROL_SESSION_NOT_CONFIGURED);
    fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_SUMMARY_LINE),
            result_text(report->safe_op_reached), result_text(report->op_reached),
            result_text(report->all_axes_enabled_reached),
            plan->motion_profile == NULL ? emaster_text(EMASTER_TEXT_CONTROL_SESSION_NOT_CONFIGURED)
                                         : result_text(report->motion_started),
            plan->motion_profile == NULL ? emaster_text(EMASTER_TEXT_CONTROL_SESSION_NOT_CONFIGURED)
                                         : result_text(report->motion_completed),
            (unsigned int)report->expected_wkc, report->actual_wkc,
            (unsigned long long)report->cycle_count, stop_source_text(report),
            safe_output_text, stop_confirmation_text(report),
            sync0_text, result_text(report->restore_init_succeeded));
    /*
     * 分类行紧跟在汇总行后面：汇总行给的是"走到哪一步"，这一行给的是"出了什么事"。
     * 两句都印，是因为它们答的问题不同——一次 WKC 不符在汇总行里只能看出"最后交换
     * 的 WKC 不对"，分不出是环尾丢站、短帧还是驱动器同步错，而那三种的排查方向相反。
     */
    fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_ERROR_CLASS_LINE),
            emaster_error_class_key(report->error_class),
            emaster_error_class_text(report->error_class),
            (unsigned int)emaster_error_class_code(report->error_class),
            (unsigned long long)report->wkc_no_frame_count,
            report->error_class_silent_axes, report->error_class_sync_axes);
    /* 无故障时"下一步：无需处理"是噪声；只有真出事才印。 */
    if (report->error_class != EMASTER_ERROR_CLASS_NONE) {
        fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_ERROR_NEXT_STEP),
                emaster_error_class_next_step(report->error_class));
    }
    if (report->first_cycle_failure.present) {
        const emaster_cycle_failure_t *failure = &report->first_cycle_failure;
        fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_FIRST_FAILURE_LINE),
                (unsigned long long)failure->exchange, session_status_text(failure->status),
                result_text(failure->wkc_available), failure->wkc_available ? failure->wkc : -1);
    }
    if (report->first_runtime_failure.present) {
        /* 变量名刻意与外层循环的 axis_index 区分，避免 -Wshadow。 */
        const emaster_runtime_failure_t *runtime_failure = &report->first_runtime_failure;
        size_t runtime_axis_index;
        size_t runtime_axis_count = runtime_failure->axis_count;

        if (runtime_axis_count > EMASTER_RUNTIME_FAILURE_MAX_AXES) {
            runtime_axis_count = EMASTER_RUNTIME_FAILURE_MAX_AXES;
        }
        fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_RUNTIME_FAILURE_LINE),
                (unsigned long long)runtime_failure->cycle_count,
                (unsigned long long)runtime_failure->exchange,
                session_status_text(runtime_failure->status),
                runtime_failure->coordinator_status, (unsigned int)runtime_axis_count,
                (int)runtime_failure->bus_slave_count);
        for (runtime_axis_index = 0U; runtime_axis_index < runtime_axis_count;
             ++runtime_axis_index) {
            fprintf(stderr,
                    emaster_text(EMASTER_TEXT_CONTROL_SESSION_RUNTIME_FAILURE_AXIS_LINE),
                    (unsigned int)(runtime_axis_index + 1U),
                    (unsigned int)runtime_failure->status_words[runtime_axis_index],
                    (unsigned int)runtime_failure->control_words[runtime_axis_index],
                    (unsigned int)runtime_failure->observed_states[runtime_axis_index],
                    result_text(runtime_failure->state_known[runtime_axis_index]),
                    result_text(runtime_failure->fault_present[runtime_axis_index]));
        }
    }
    if (report->audit.omitted_pdo_samples > 0U) {
        fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_AUDIT_TRUNCATED),
                (unsigned long long)report->audit.omitted_pdo_samples);
    }
    /* 停机阶段的截断单独报：它意味着审计预留额度偏小，与周期阶段的截断不是一回事，
     * 合并成一个数就看不出是哪一段被吃光了。 */
    if (report->audit.omitted_final_samples > 0U) {
        fprintf(stderr,
                emaster_text(EMASTER_TEXT_CONTROL_SESSION_AUDIT_FINAL_TRUNCATED),
                (unsigned long long)report->audit.omitted_final_samples);
    }
    if (report->status == EMASTER_CONTROL_SESSION_OK) {
        fputs(emaster_text(EMASTER_TEXT_CONTROL_SESSION_SUCCESS), stderr);
    } else if (report->status == EMASTER_CONTROL_SESSION_STOP_UNCONFIRMED) {
        /* 未确认不是"失败"：轴确实停了，只是没碰到判据。停在 stderr 上是因为
         * 退出码仍非 0——脚本按失败处理，人看的这句得说清是哪一种。 */
        fputs(emaster_text(EMASTER_TEXT_CONTROL_SESSION_UNCONFIRMED_DONE), stderr);
    } else {
        fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_FAILED),
                session_status_text(report->status));
        /* 是否发出过安全输出单独成句：通信不可用时停机路径整个不执行，
         * 这时报告里没有任何停用确认，不能用一句"已尝试"盖过去。 */
        fputs(emaster_text(report->safe_output_sent
                               ? EMASTER_TEXT_CONTROL_SESSION_SAFE_OUTPUT_SENT
                               : EMASTER_TEXT_CONTROL_SESSION_SAFE_OUTPUT_ABSENT),
              stderr);
    }
    /* 打印报告实际落盘的绝对路径，而不是配置里的相对路径：相对路径按进程 CWD
     * 解析，"报告保存到 runtime/reports/..." 这句提示本身不告诉你它在哪。 */
    const char *report_path = report->report_path[0] != '\0'
                                  ? report->report_path
                                  : plan->deployment->run_report_path;
    if (published) {
        fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_REPORT_SAVED), report_path);
    } else {
        fprintf(stderr, emaster_text(EMASTER_TEXT_CONTROL_SESSION_REPORT_FAILED), report_path);
    }
}
