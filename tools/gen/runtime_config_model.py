"""运行配置生成器使用的结构化模型和解析规则。"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

# 报告历史副本的默认保留份数。
#
# 曾经是 20，理由是"20 份够反复对比"。实践把这个数字证伪了：台架上同一个前缀连跑
# 十几轮做 A/B，第 21 轮就把第一轮的底稿删了——而"哪一轮丢过帧、丢了几次"恰恰要
# 靠回头比对才能回答（P12.29 就是这么丢了 P11.5 的 r5–r10）。削旧本身不吭声又加重
# 了后果：报告没了，也不知道是被削掉的。
#
# 现在按"一个前缀下能留住整个试验周期的全部轮次"取值。单份报告审计封顶后约
# 35–327 MB，200 份约 25 GB；台架机上 runtime/ 所在的 886 GB 卷用掉 9%，放得下。
# 想要保留更久或一份不留，在部署配置里写 report_archive_keep。
DEFAULT_REPORT_ARCHIVE_KEEP = 200

# 枚举词表：每个枚举的合法取值**全集**，以及它在 C 里的符号前缀。
#
# 校验和生成器都读这一张表，但读的是不同的东西：校验问"这个值合法吗"，
# 生成器要的是整张表 —— 生成器按表为每个取值生成一条 strcmp 分支，而不是
# 按"这批配置里出现过什么"。按内容生成的话，客户交一份用了别的取值的配置
# 进来，已经建好的二进制就解析不了，而客户不该为此重编主站。
#
# 表里的符号名必须与 include/emaster/config/runtime_config.h 的枚举逐一对上：
# 表全了、头文件少了，生成物连编译都过不去，比运行期静默解析失败响得多。
ENUM_VOCABULARY: dict[str, tuple[str, tuple[str, ...]]] = {
    "operation_approval": ("EMASTER_OPERATION_PROFILE_", ("draft", "approved")),
    "sync_strategy": ("EMASTER_SYNC_STRATEGY_", ("sm", "dc")),
    "mode_display": ("EMASTER_MODE_DISPLAY_", ("required", "diagnostic")),
    "mode_quantity": (
        "EMASTER_MODE_QUANTITY_",
        ("none", "position", "velocity", "torque"),
    ),
    "sdo_value": (
        "EMASTER_CONFIG_SDO_VALUE_",
        ("u8", "i8", "u16", "i16", "u32", "i32"),
    ),
    "motion_approval": ("EMASTER_MOTION_PROFILE_", ("draft", "approved")),
    "trajectory": (
        "EMASTER_MOTION_TRAJECTORY_",
        ("relative_linear_position", "constant_velocity"),
    ),
    "coordinate": ("EMASTER_MOTION_COORDINATE_", ("motor_rotor", "output_shaft")),
}


def enum_values(kind: str) -> tuple[str, ...]:
    """这个枚举允许的全部取值。"""
    return ENUM_VOCABULARY[kind][1]


def enum_identifiers(kind: str) -> list[str]:
    """这个枚举在 C 里的全部符号，排序后用于生成 strcmp 链。"""
    prefix, values = ENUM_VOCABULARY[kind]
    return sorted(prefix + value.upper() for value in values)


def load_documents(paths: list[Path], kind: str) -> list[dict[str, Any]]:
    """按传入顺序读取 JSON 对象，输入错误直接使构建失败。"""
    documents: list[dict[str, Any]] = []
    for path in paths:
        document = json.loads(path.read_text(encoding="utf-8-sig"))
        if not isinstance(document, dict):
            raise ValueError(f"{kind}配置 {path} 必须是 JSON 对象")
        documents.append(document)
    return documents


def required_string(document: dict[str, Any], field: str, kind: str) -> str:
    """读取非空字符串，避免无效配置进入生成后的只读目录。"""
    value = document.get(field)
    if not isinstance(value, str) or not value.strip():
        raise ValueError(f"{kind}缺少非空字段 {field}")
    return value


def parse_unsigned(value: object, field: str, maximum: int) -> int:
    """解析十六进制无符号参数，并限制到目标 C 类型的范围。"""
    if not isinstance(value, str) or not value.startswith("0x"):
        raise ValueError(f"{field} 必须是十六进制字符串")
    number = int(value, 16)
    if not 0 <= number <= maximum:
        raise ValueError(f"{field} 超出范围")
    return number


def optional_unsigned(value: object, field: str, maximum: int) -> tuple[bool, int]:
    """保留可选无符号参数的“未配置”状态，不擅自补默认值。"""
    if value is None:
        return False, 0
    return True, parse_unsigned(value, field, maximum)


def optional_signed(value: object, field: str) -> tuple[bool, int]:
    """解析可选的 32 位有符号参数，同时返回存在标志。"""
    if value is None:
        return False, 0
    if (
        not isinstance(value, int)
        or isinstance(value, bool)
        or not -(1 << 31) <= value < (1 << 31)
    ):
        raise ValueError(f"{field} 必须是 32 位有符号整数或 null")
    return True, value


def optional_positive_integer(
    value: object, field: str, maximum: int
) -> tuple[bool, int]:
    """解析可选正整数，同时返回存在标志。"""
    if value is None:
        return False, 0
    if (
        not isinstance(value, int)
        or isinstance(value, bool)
        or not 0 < value <= maximum
    ):
        raise ValueError(f"{field} 必须是正整数或 null")
    return True, value


def optional_non_negative_integer(
    value: object, field: str, maximum: int
) -> tuple[bool, int]:
    """解析可选非负整数，同时返回存在标志。

    与 optional_unsigned 的区别是它读十进制 JSON 数字而不是十六进制字符串，与
    optional_positive_integer 的区别是它接受 0——CPU 核编号 0 和"超时为 0 表示
    用默认值"都要求这一条。真的用 0 表示"未配置"的地方不能换用它。
    """
    if value is None:
        return False, 0
    if (
        not isinstance(value, int)
        or isinstance(value, bool)
        or not 0 <= value <= maximum
    ):
        raise ValueError(f"{field} 必须是非负整数或 null")
    return True, value


def topology_values(documents: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """提取并稳定排序拓扑，保留由配置决定的任意从站数量。"""
    values = []
    seen: set[str] = set()
    for document in documents:
        topology_id = required_string(document, "topology_id", "拓扑配置")
        if topology_id in seen:
            raise ValueError(f"拓扑 ID 重复：{topology_id}")
        seen.add(topology_id)
        status = required_string(document, "status", f"拓扑 {topology_id}")
        slaves = document.get("slaves")
        if not isinstance(slaves, list):
            raise ValueError(f"拓扑 {topology_id} 的 slaves 必须是数组")
        if not slaves and not document.get("sensors"):
            # 空轴列表只有在有传感器时才有意义：一份没有任何从站的拓扑没有用途。
            raise ValueError(
                f"拓扑 {topology_id} 既没有轴也没有传感器；至少要有一样"
            )

        entries = []
        positions: set[int] = set()
        axis_ids: set[str] = set()
        serial_numbers: set[int] = set()
        for slave in slaves:
            if not isinstance(slave, dict):
                raise ValueError(f"拓扑 {topology_id} 的从站条目必须是对象")
            position = slave.get("position")
            if (
                not isinstance(position, int)
                or isinstance(position, bool)
                or position <= 0
            ):
                raise ValueError(f"拓扑 {topology_id} 的从站位置必须是正整数")
            axis_id = required_string(slave, "axis_id", f"拓扑 {topology_id} 的从站")
            profile_id = required_string(
                slave, "profile_id", f"拓扑 {topology_id} 的从站"
            )
            serial_present, serial_number = optional_positive_integer(
                slave.get("serial_number"),
                f"拓扑 {topology_id} 的从站 {axis_id} 的 serial_number",
                0xFFFFFFFF,
            )
            if position in positions or axis_id in axis_ids:
                raise ValueError(f"拓扑 {topology_id} 的位置或轴 ID 重复")
            if serial_present:
                if serial_number in serial_numbers:
                    raise ValueError(
                        f"拓扑 {topology_id} 的序列号 {serial_number} 重复；"
                        "一个序列号只能绑定一根轴"
                    )
                serial_numbers.add(serial_number)
            positions.add(position)
            axis_ids.add(axis_id)
            entries.append(
                (position, axis_id, profile_id, serial_number if serial_present else 0)
            )

        entries.sort(key=lambda item: item[0])

        # 传感器段可缺省：旧配置没有它时为空，轴路径行为不变。
        sensors = document.get("sensors")
        sensor_entries: list[tuple[int, str, str, int]] = []
        if sensors is not None:
            if not isinstance(sensors, list):
                raise ValueError(f"拓扑 {topology_id} 的 sensors 必须是数组")
            sensor_ids: set[str] = set()
            for sensor in sensors:
                if not isinstance(sensor, dict):
                    raise ValueError(f"拓扑 {topology_id} 的传感器条目必须是对象")
                position = sensor.get("position")
                if (
                    not isinstance(position, int)
                    or isinstance(position, bool)
                    or position <= 0
                ):
                    raise ValueError(f"拓扑 {topology_id} 的传感器位置必须是正整数")
                if position in positions:
                    raise ValueError(
                        f"拓扑 {topology_id} 的传感器位置 {position} 与轴冲突；"
                        "同一个环上位置不能既是轴又是传感器"
                    )
                sensor_id = required_string(
                    sensor, "sensor_id", f"拓扑 {topology_id} 的传感器"
                )
                profile_id = required_string(
                    sensor, "profile_id", f"拓扑 {topology_id} 的传感器"
                )
                if sensor_id in sensor_ids:
                    raise ValueError(f"拓扑 {topology_id} 的传感器 ID 重复：{sensor_id}")
                sensor_ids.add(sensor_id)
                serial_present, serial_number = optional_positive_integer(
                    sensor.get("serial_number"),
                    f"拓扑 {topology_id} 的传感器 {sensor_id} 的 serial_number",
                    0xFFFFFFFF,
                )
                sensor_entries.append(
                    (position, sensor_id, profile_id, serial_number if serial_present else 0)
                )
            sensor_entries.sort(key=lambda item: item[0])

        # 总线位置从 1 开始，轴与传感器合起来必须连续：中间留空意味着环上有台从站
        # 谁都不认，启动时会被当成"未配置从站"拒绝，不如在生成期就说清楚。
        used = positions | {item[0] for item in sensor_entries}
        if used != set(range(1, len(entries) + len(sensor_entries) + 1)):
            raise ValueError(
                f"拓扑 {topology_id} 的轴与传感器位置必须从 1 连续排列、互不重叠"
            )
        values.append(
            {
                "id": topology_id,
                "status": status,
                "slaves": entries,
                "sensors": sensor_entries,
            }
        )
    return sorted(values, key=lambda item: item["id"])


def operation_values(
    documents: list[dict[str, Any]],
    profiles: dict[str, dict[str, Any]] | None = None,
) -> list[dict[str, Any]]:
    """解析运行方案，并校验其设备、PDO 与模式字段引用。"""
    values = []
    seen: set[str] = set()
    for document in documents:
        operation_id = required_string(document, "operation_profile_id", "运行方案")
        if operation_id in seen:
            raise ValueError(f"运行方案 ID 重复：{operation_id}")
        seen.add(operation_id)
        status = required_string(document, "status", f"运行方案 {operation_id}")
        if status not in enum_values("operation_approval"):
            raise ValueError(
                f"运行方案 {operation_id} 的 status 必须是 draft 或 approved"
            )
        device_profile_id = required_string(
            document, "device_profile_id", f"运行方案 {operation_id}"
        )
        pdo_set_id = required_string(
            document, "pdo_set_id", f"运行方案 {operation_id}"
        )

        device = profiles.get(device_profile_id) if profiles is not None else None
        if profiles is not None and device is None:
            raise ValueError(
                f"运行方案 {operation_id} 引用了未知设备配置：{device_profile_id}"
            )
        pdo_set = None
        if device is not None and isinstance(device.get("pdo_sets"), list):
            pdo_set = next(
                (
                    item
                    for item in device["pdo_sets"]
                    if isinstance(item, dict) and item.get("id") == pdo_set_id
                ),
                None,
            )
        if profiles is not None and pdo_set is None:
            raise ValueError(
                f"运行方案 {operation_id} 的 pdo_set_id 不存在：{pdo_set_id}"
            )

        sync = document.get("sync")
        if not isinstance(sync, dict):
            raise ValueError(f"运行方案 {operation_id} 缺少 sync 对象")
        strategy = required_string(sync, "strategy", f"运行方案 {operation_id} 的 sync")
        if strategy not in enum_values("sync_strategy"):
            raise ValueError(f"运行方案 {operation_id} 的同步策略必须是 sm 或 dc")
        assign_present, assign_activate = optional_unsigned(
            sync.get("assign_activate"),
            f"运行方案 {operation_id} 的 assign_activate",
            0xFFFFFFFF,
        )
        cycle_present, cycle_ns = optional_positive_integer(
            sync.get("cycle_ns"),
            f"运行方案 {operation_id} 的 cycle_ns",
            0xFFFFFFFF,
        )
        phase_present, process_data_phase_ns = optional_positive_integer(
            sync.get("process_data_phase_ns"),
            f"运行方案 {operation_id} 的 process_data_phase_ns",
            0xFFFFFFFF,
        )
        startup_present, dc_startup_cycles = optional_positive_integer(
            sync.get("dc_startup_cycles"),
            f"运行方案 {operation_id} 的 dc_startup_cycles",
            0xFFFFFFFF,
        )
        shift_present, shift_ns = optional_signed(
            sync.get("sync0_shift_ns"),
            f"运行方案 {operation_id} 的 sync0_shift_ns",
        )
        sm2_present, sm2_type = optional_unsigned(
            sync.get("sm2_sync_type"),
            f"运行方案 {operation_id} 的 sm2_sync_type",
            0xFFFF,
        )
        sm3_present, sm3_type = optional_unsigned(
            sync.get("sm3_sync_type"),
            f"运行方案 {operation_id} 的 sm3_sync_type",
            0xFFFF,
        )

        # 草案允许参数为 null；只有显式批准的方案才具备运行资格。
        if status == "approved":
            required_sync_parameters = {
                "assign_activate": assign_present,
                "cycle_ns": cycle_present,
                "sm2_sync_type": sm2_present,
                "sm3_sync_type": sm3_present,
            }
            missing_parameters = [
                field
                for field, present in required_sync_parameters.items()
                if not present
            ]
            if strategy == "dc":
                if not shift_present:
                    missing_parameters.append("sync0_shift_ns")
                if not phase_present:
                    missing_parameters.append("process_data_phase_ns")
                if not startup_present:
                    missing_parameters.append("dc_startup_cycles")
            if missing_parameters:
                raise ValueError(
                    f"已批准运行方案 {operation_id} 缺少同步参数："
                    f"{', '.join(missing_parameters)}"
                )
        if (
            strategy == "dc"
            and cycle_present
            and phase_present
            and process_data_phase_ns >= cycle_ns
        ):
            raise ValueError(
                f"运行方案 {operation_id} 的 process_data_phase_ns 必须小于 cycle_ns"
            )

        modes = document.get("modes", [])
        if not isinstance(modes, list):
            raise ValueError(f"运行方案 {operation_id} 的 modes 必须是数组")
        mode_values = []
        mode_ids: set[str] = set()
        for mode in modes:
            if not isinstance(mode, dict):
                raise ValueError(f"运行方案 {operation_id} 的模式条目必须是对象")
            mode_id = required_string(
                mode, "id", f"运行方案 {operation_id} 的模式"
            )
            mode_value = mode.get("value")
            if (
                mode_id in mode_ids
                or not isinstance(mode_value, int)
                or isinstance(mode_value, bool)
            ):
                raise ValueError(f"运行方案 {operation_id} 的模式 ID 或数值无效")
            if not -128 <= mode_value <= 127:
                raise ValueError(
                    f"运行方案 {operation_id} 的模式值必须是有符号 8 位整数"
                )

            required_rx_fields = mode.get("required_rx_fields", [])
            required_tx_fields = mode.get("required_tx_fields", [])
            for field_name, field_values in (
                ("required_rx_fields", required_rx_fields),
                ("required_tx_fields", required_tx_fields),
            ):
                if not isinstance(field_values, list) or any(
                    not isinstance(field, str) or not field.strip()
                    for field in field_values
                ):
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} 的 "
                        f"{field_name} 必须是字符串数组"
                    )
                if len(field_values) != len(set(field_values)):
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} 的 "
                        f"{field_name} 不能重复"
                    )
                if pdo_set is not None:
                    direction = "rx" if field_name == "required_rx_fields" else "tx"
                    available_fields = {
                        entry.get("name")
                        for mapping in pdo_set.get(direction, {}).get("mappings", [])
                        if isinstance(mapping, dict)
                        for entry in mapping.get("entries", [])
                        if isinstance(entry, dict)
                    }
                    unknown_fields = set(field_values) - available_fields
                    if unknown_fields:
                        raise ValueError(
                            f"运行方案 {operation_id} 的模式 {mode_id} 引用了"
                            f"不存在的 PDO 字段：{', '.join(sorted(unknown_fields))}"
                        )

            mode_display_policy = mode.get("mode_display_policy")
            if mode_display_policy not in enum_values("mode_display"):
                raise ValueError(
                    f"运行方案 {operation_id} 的模式 {mode_id} 必须明确声明 "
                    "mode_display_policy 为 required 或 diagnostic"
                )

            quantity = mode.get("quantity")
            if quantity not in enum_values("mode_quantity"):
                raise ValueError(
                    f"运行方案 {operation_id} 的模式 {mode_id} 必须明确声明 quantity 为 "
                    f"{'、'.join(enum_values('mode_quantity'))} 之一——"
                    "目标通道收的那个数是什么量，主站不从模式号猜"
                )

            sdo_writes_value = mode.get("safeop_to_op_sdo_writes", [])
            if not isinstance(sdo_writes_value, list):
                raise ValueError(
                    f"运行方案 {operation_id} 的模式 {mode_id} 的 "
                    "safeop_to_op_sdo_writes 必须是数组"
                )
            sdo_writes = []
            sdo_addresses: set[tuple[int, int]] = set()
            for command in sdo_writes_value:
                if not isinstance(command, dict):
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} 包含无效 SDO 写入"
                    )
                index = parse_unsigned(
                    command.get("index"),
                    f"运行方案 {operation_id} 的模式 {mode_id} SDO index",
                    0xFFFF,
                )
                subindex = command.get("subindex")
                if (
                    not isinstance(subindex, int)
                    or isinstance(subindex, bool)
                    or not 0 <= subindex <= 0xFF
                ):
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} SDO subindex 超出范围"
                    )
                value_type = command.get("type")
                limits = {
                    "u8": (0, (1 << 8) - 1),
                    "i8": (-(1 << 7), (1 << 7) - 1),
                    "u16": (0, (1 << 16) - 1),
                    "i16": (-(1 << 15), (1 << 15) - 1),
                    "u32": (0, (1 << 32) - 1),
                    "i32": (-(1 << 31), (1 << 31) - 1),
                }
                if value_type not in limits:
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} SDO 类型无效"
                    )
                configured_value = command.get("value")
                if isinstance(configured_value, str) and configured_value.startswith("0x"):
                    value = int(configured_value, 16)
                elif isinstance(configured_value, int) and not isinstance(configured_value, bool):
                    value = configured_value
                else:
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} SDO value 必须是整数或十六进制字符串"
                    )
                minimum, maximum = limits[value_type]
                if not minimum <= value <= maximum:
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} SDO value 超出 {value_type} 范围"
                    )
                address = (index, subindex)
                if address in sdo_addresses:
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} SDO 地址重复"
                    )
                sdo_addresses.add(address)
                sdo_writes.append(
                    {"index": index, "subindex": subindex, "type": value_type, "value": value}
                )

            final_reads_value = mode.get("final_sdo_reads", [])
            if not isinstance(final_reads_value, list):
                raise ValueError(
                    f"运行方案 {operation_id} 的模式 {mode_id} 的 "
                    "final_sdo_reads 必须是数组"
                )
            final_reads = []
            final_read_names: set[str] = set()
            final_read_addresses: set[tuple[int, int]] = set()
            for read in final_reads_value:
                if not isinstance(read, dict):
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} 包含无效诊断读取"
                    )
                name = required_string(
                    read, "name",
                    f"运行方案 {operation_id} 的模式 {mode_id} 诊断读取",
                )
                index = parse_unsigned(
                    read.get("index"),
                    f"运行方案 {operation_id} 的模式 {mode_id} 诊断读取 index",
                    0xFFFF,
                )
                subindex = read.get("subindex")
                value_type = read.get("type")
                if (
                    not isinstance(subindex, int)
                    or isinstance(subindex, bool)
                    or not 0 <= subindex <= 0xFF
                ):
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} "
                        "诊断读取 subindex 超出范围"
                    )
                if value_type not in enum_values("sdo_value"):
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} "
                        f"诊断读取 {name} 的类型无效"
                    )
                address = (index, subindex)
                if name in final_read_names or address in final_read_addresses:
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} "
                        "诊断读取名称或地址重复"
                    )
                final_read_names.add(name)
                final_read_addresses.add(address)
                final_reads.append(
                    {
                        "name": name,
                        "index": index,
                        "subindex": subindex,
                        "type": value_type,
                    }
                )

            # 完成时限（回零）。这里只做类型与归属检查；"选中的回零模式必须给正数"
            # 要等 selected_mode_id 解析完才能判（见下面）。未选中的模式写 0 是允许的：
            # 设备的模式集合里可以带一条 homing，而这次跑的是 csp。
            completion_timeout = mode.get("completion_timeout_ms", 0)
            if (
                not isinstance(completion_timeout, int)
                or isinstance(completion_timeout, bool)
                or not 0 <= completion_timeout <= 0xFFFFFFFF
            ):
                raise ValueError(
                    f"运行方案 {operation_id} 的模式 {mode_id} 的 "
                    "completion_timeout_ms 必须是 0..4294967295 的整数（毫秒）"
                )
            if quantity != "none" and completion_timeout != 0:
                raise ValueError(
                    f"运行方案 {operation_id} 的模式 {mode_id} 的 "
                    "completion_timeout_ms 只对 quantity=none 的模式有定义；"
                    "其它模式请删掉这个键（或写 0）"
                )

            if device is not None:
                supported_modes = device.get("protocol", {}).get(
                    "supported_modes", {}
                )
                if isinstance(supported_modes, dict) and mode_id not in supported_modes:
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} 未在设备目录声明"
                    )
                if (
                    isinstance(supported_modes, dict)
                    and mode_id in supported_modes
                    and mode_value != supported_modes[mode_id]
                ):
                    raise ValueError(
                        f"运行方案 {operation_id} 的模式 {mode_id} 数值与设备目录不一致"
                    )
            mode_ids.add(mode_id)
            mode_values.append(
                {
                    "id": mode_id,
                    "value": mode_value,
                    "quantity": quantity,
                    "rx_fields": required_rx_fields,
                    "tx_fields": required_tx_fields,
                    "mode_display_policy": mode_display_policy,
                    "safeop_to_op_sdo_writes": sdo_writes,
                    "final_sdo_reads": final_reads,
                    "completion_timeout_ms": completion_timeout,
                }
            )

        selected_mode_id = document.get("selected_mode_id")
        if selected_mode_id is not None and (
            not isinstance(selected_mode_id, str) or not selected_mode_id.strip()
        ):
            raise ValueError(
                f"运行方案 {operation_id} 的 selected_mode_id 必须是非空字符串或 null"
            )
        if selected_mode_id is not None and selected_mode_id not in mode_ids:
            raise ValueError(
                f"运行方案 {operation_id} 的 selected_mode_id 不在 modes 中："
                f"{selected_mode_id}"
            )
        if status == "approved" and selected_mode_id is None:
            raise ValueError(
                f"已批准运行方案 {operation_id} 缺少 selected_mode_id"
            )
        if selected_mode_id is not None:
            selected_mode = next(
                (mode for mode in mode_values if mode["id"] == selected_mode_id),
                None,
            )
            # 回零：参考点搜寻由驱动器自己走，主站除了等状态位没有第二只手。没有期限，
            # 一台找不到参考点的驱动器会让会话一直使能着等下去。这一档必须显式给正数，
            # 不替客户编一个"看起来合理"的毫秒数。
            if (
                selected_mode is not None
                and selected_mode["quantity"] == "none"
                and selected_mode["completion_timeout_ms"] == 0
            ):
                raise ValueError(
                    f"运行方案 {operation_id} 选中的模式 {selected_mode_id} 声明 "
                    "quantity=none（由驱动器自己完成，主站只发启动并核对结果），"
                    "必须在 modes 里给 completion_timeout_ms（正整数，毫秒）"
                )
        mode_initialization = pdo_set.get("mode_initialization") if pdo_set is not None else None
        if isinstance(mode_initialization, dict) and selected_mode_id is not None:
            selected_mode = next(
                (mode for mode in mode_values if mode["id"] == selected_mode_id),
                None,
            )
            if selected_mode is None or selected_mode["value"] != mode_initialization.get("value"):
                raise ValueError(
                    f"运行方案 {operation_id} 的模式值与所选 PDO 模块初始化值不一致"
                )

        values.append(
            {
                "id": operation_id,
                "status": status,
                "device_profile_id": device_profile_id,
                "pdo_set_id": pdo_set_id,
                "strategy": strategy,
                "assign_present": assign_present,
                "assign_activate": assign_activate,
                "cycle_present": cycle_present,
                "cycle_ns": cycle_ns,
                "phase_present": phase_present,
                "process_data_phase_ns": process_data_phase_ns,
                "startup_present": startup_present,
                "dc_startup_cycles": dc_startup_cycles,
                "shift_present": shift_present,
                "shift_ns": shift_ns,
                "sm2_present": sm2_present,
                "sm2_type": sm2_type,
                "sm3_present": sm3_present,
                "sm3_type": sm3_type,
                "selected_mode_id": selected_mode_id,
                "modes": mode_values,
            }
        )
    return sorted(values, key=lambda item: item["id"])


def motion_values(documents: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """解析独立运动方案，所有轨迹和边界参数都必须由配置显式给出。"""
    values: list[dict[str, Any]] = []
    seen: set[str] = set()
    for document in documents:
        profile_id = required_string(document, "motion_profile_id", "运动方案")
        if profile_id in seen:
            raise ValueError(f"运动方案 ID 重复：{profile_id}")
        seen.add(profile_id)
        status = required_string(document, "status", f"运动方案 {profile_id}")
        if status not in enum_values("motion_approval"):
            raise ValueError(f"运动方案 {profile_id} 的 status 必须是 draft 或 approved")
        required_mode_id = required_string(
            document, "required_mode_id", f"运动方案 {profile_id}"
        )
        trajectory = required_string(document, "trajectory", f"运动方案 {profile_id}")
        if trajectory not in enum_values("trajectory"):
            raise ValueError(f"运动方案 {profile_id} 使用了不支持的轨迹：{trajectory}")
        coordinate = required_string(document, "coordinate_frame", f"运动方案 {profile_id}")
        if coordinate not in enum_values("coordinate"):
            raise ValueError(
                f"运动方案 {profile_id} 的 coordinate_frame 必须是 motor_rotor 或 output_shaft"
            )

        duration_ms = document.get("duration_ms")
        settle_ms = document.get("settle_ms")
        if (
            not isinstance(duration_ms, int)
            or isinstance(duration_ms, bool)
            or not 0 < duration_ms <= 0xFFFFFFFF
        ):
            raise ValueError(f"运动方案 {profile_id} 的 duration_ms 必须是正整数")
        if (
            not isinstance(settle_ms, int)
            or isinstance(settle_ms, bool)
            or not 0 <= settle_ms <= 0xFFFFFFFF
        ):
            raise ValueError(f"运动方案 {profile_id} 的 settle_ms 必须是非负整数")

        axes = document.get("axes")
        if not isinstance(axes, list) or not axes:
            raise ValueError(f"运动方案 {profile_id} 的 axes 必须是非空数组")
        axis_values: list[dict[str, Any]] = []
        axis_ids: set[str] = set()
        for axis in axes:
            if not isinstance(axis, dict):
                raise ValueError(f"运动方案 {profile_id} 的轴条目必须是对象")
            axis_id = required_string(axis, "axis_id", f"运动方案 {profile_id} 的轴")
            relative_angle = axis.get("relative_angle_millidegrees")
            target_velocity = axis.get("target_velocity_millidegrees_per_second", 0)
            acceleration = axis.get("acceleration_millidegrees_per_second2", 0)
            deceleration = axis.get("deceleration_millidegrees_per_second2", 0)
            following_error = axis.get("max_following_error_millidegrees")
            velocity_error = axis.get("max_velocity_error_millidegrees_per_second", 0)
            expected_scale = axis.get("expected_position_scale")
            if axis_id in axis_ids:
                raise ValueError(f"运动方案 {profile_id} 的轴 ID 重复：{axis_id}")
            if (
                not isinstance(relative_angle, int)
                or isinstance(relative_angle, bool)
                or not -(1 << 31) <= relative_angle < (1 << 31)
            ):
                raise ValueError(
                    f"运动方案 {profile_id} 的轴 {axis_id} 相对角度必须是 32 位整数"
                )
            if (
                not isinstance(target_velocity, int)
                or isinstance(target_velocity, bool)
                or not -(1 << 31) <= target_velocity < (1 << 31)
            ):
                raise ValueError(
                    f"运动方案 {profile_id} 的轴 {axis_id} 目标速度必须是 32 位整数"
                )
            for value, name in (
                (acceleration, "加速度"),
                (deceleration, "减速度"),
                (velocity_error, "速度误差边界"),
            ):
                if not isinstance(value, int) or isinstance(value, bool) or not 0 <= value <= 0xFFFFFFFF:
                    raise ValueError(
                        f"运动方案 {profile_id} 的轴 {axis_id}{name}必须是非负整数"
                    )
            if trajectory == "constant_velocity" and target_velocity == 0:
                raise ValueError(
                    f"速度运动方案 {profile_id} 的轴 {axis_id} 目标速度不能为零"
                )
            if (
                not isinstance(following_error, int)
                or isinstance(following_error, bool)
                or not 0 < following_error <= 0xFFFFFFFF
            ):
                raise ValueError(
                    f"运动方案 {profile_id} 的轴 {axis_id} 跟随误差边界必须是正整数"
                )
            # max_step_millidegrees 已删：它比的是相邻两条目标的差，于是同一个配置在
            # 200 Hz 与 1 kHz 下允许的速度差四倍——那是客户端该定的数。这里不收它，
            # 老配置里留着这个键也不再被读（运行时换成了 external_target_max_offset_
            # millidegrees 的距离判据）。
            if not isinstance(expected_scale, dict):
                raise ValueError(
                    f"运动方案 {profile_id} 的轴 {axis_id} 缺少 expected_position_scale"
                )
            scale_values: dict[str, int] = {}
            for field in (
                "encoder_increments",
                "encoder_motor_revolutions",
                "gear_motor_revolutions",
                "gear_shaft_revolutions",
            ):
                value = expected_scale.get(field)
                if (
                    not isinstance(value, int)
                    or isinstance(value, bool)
                    or not 0 < value <= 0xFFFFFFFF
                ):
                    raise ValueError(
                        f"运动方案 {profile_id} 的轴 {axis_id} 换算前提 {field} "
                        "必须是正整数"
                    )
                scale_values[field] = value
            axis_ids.add(axis_id)
            axis_values.append(
                {
                    "axis_id": axis_id,
                    "relative_angle_millidegrees": relative_angle,
                    "target_velocity_millidegrees_per_second": target_velocity,
                    "acceleration_millidegrees_per_second2": acceleration,
                    "deceleration_millidegrees_per_second2": deceleration,
                    "max_following_error_millidegrees": following_error,
                    "max_velocity_error_millidegrees_per_second": velocity_error,
                    "expected_position_scale": scale_values,
                }
            )
        values.append(
            {
                "id": profile_id,
                "status": status,
                "required_mode_id": required_mode_id,
                "trajectory": trajectory,
                "coordinate": coordinate,
                "duration_ms": duration_ms,
                "settle_ms": settle_ms,
                "axes": sorted(axis_values, key=lambda item: item["axis_id"]),
            }
        )
    return sorted(values, key=lambda item: item["id"])


def deployment_values(
    documents: list[dict[str, Any]],
    topologies: list[dict[str, Any]],
    operations: list[dict[str, Any]],
    motions: list[dict[str, Any]],
) -> list[dict[str, Any]]:
    """解析部署绑定，并确保部署只引用已批准且完整覆盖拓扑的方案。"""
    values = []
    seen: set[str] = set()
    topology_by_id = {topology["id"]: topology for topology in topologies}
    operation_by_id = {operation["id"]: operation for operation in operations}
    operation_ids = set(operation_by_id)
    motion_by_id = {motion["id"]: motion for motion in motions}
    for document in documents:
        deployment_id = required_string(document, "deployment_id", "部署配置")
        if deployment_id in seen:
            raise ValueError(f"部署 ID 重复：{deployment_id}")
        seen.add(deployment_id)
        topology_id = required_string(
            document, "topology_id", f"部署 {deployment_id}"
        )
        if topology_id not in topology_by_id:
            raise ValueError(f"部署 {deployment_id} 引用了未知拓扑：{topology_id}")

        management = document.get("management_interface")
        if management is not None and (
            not isinstance(management, str) or not management.strip()
        ):
            raise ValueError(
                f"部署 {deployment_id} 的 management_interface 必须是非空字符串"
            )
        operation_profile_ids = document.get("operation_profile_ids", [])
        if not isinstance(operation_profile_ids, list) or any(
            not isinstance(item, str) or not item.strip()
            for item in operation_profile_ids
        ):
            raise ValueError(
                f"部署 {deployment_id} 的 operation_profile_ids 必须是字符串数组"
            )
        if len(operation_profile_ids) != len(set(operation_profile_ids)):
            raise ValueError(f"部署 {deployment_id} 的运行方案 ID 不能重复")
        unknown = set(operation_profile_ids) - operation_ids
        if unknown:
            raise ValueError(
                f"部署 {deployment_id} 引用了未知运行方案："
                f"{', '.join(sorted(unknown))}"
            )
        unapproved = [
            operation_id
            for operation_id in operation_profile_ids
            if operation_by_id[operation_id]["status"] != "approved"
        ]
        if unapproved:
            raise ValueError(
                f"部署 {deployment_id} 只能引用已批准运行方案："
                f"{', '.join(unapproved)}"
            )

        if operation_profile_ids:
            selected_profile_ids = [
                operation_by_id[operation_id]["device_profile_id"]
                for operation_id in operation_profile_ids
            ]
            if len(selected_profile_ids) != len(set(selected_profile_ids)):
                raise ValueError(
                    f"部署 {deployment_id} 对同一设备配置只能启用一个运行方案"
                )
            topology_profile_ids = {
                profile_id
                for _, _, profile_id, _ in topology_by_id[topology_id]["slaves"]
            }
            if set(selected_profile_ids) != topology_profile_ids:
                raise ValueError(
                    f"部署 {deployment_id} 的运行方案必须完整覆盖拓扑中的设备配置"
                )
            cycle_values = {
                operation_by_id[operation_id]["cycle_ns"]
                for operation_id in operation_profile_ids
            }
            if len(cycle_values) != 1:
                raise ValueError(
                    f"部署 {deployment_id} 启用的运行方案必须使用相同周期"
                )
            dc_phase_values = {
                operation_by_id[operation_id]["process_data_phase_ns"]
                for operation_id in operation_profile_ids
                if operation_by_id[operation_id]["strategy"] == "dc"
            }
            if len(dc_phase_values) > 1:
                raise ValueError(
                    f"部署 {deployment_id} 启用的 DC 运行方案必须使用相同过程帧相位"
                )

        motion_profile_id = document.get("motion_profile_id")
        if motion_profile_id is not None and (
            not isinstance(motion_profile_id, str) or not motion_profile_id.strip()
        ):
            raise ValueError(
                f"部署 {deployment_id} 的 motion_profile_id 必须是非空字符串或 null"
            )
        if motion_profile_id is not None:
            motion = motion_by_id.get(motion_profile_id)
            if motion is None:
                raise ValueError(f"部署 {deployment_id} 引用了未知运动方案：{motion_profile_id}")
            if motion["status"] != "approved":
                raise ValueError(f"部署 {deployment_id} 只能引用已批准运动方案：{motion_profile_id}")
            selected_modes = {
                operation_by_id[operation_id]["selected_mode_id"]
                for operation_id in operation_profile_ids
            }
            if selected_modes != {motion["required_mode_id"]}:
                raise ValueError(
                    f"部署 {deployment_id} 的运行模式与运动方案要求不一致"
                )
            topology_axis_ids = {
                axis_id for _, axis_id, _, _ in topology_by_id[topology_id]["slaves"]
            }
            motion_axis_ids = {axis["axis_id"] for axis in motion["axes"]}
            if motion_axis_ids != topology_axis_ids:
                raise ValueError(
                    f"部署 {deployment_id} 的运动方案必须完整覆盖拓扑中的全部轴"
                )

        error_recovery_policy_id = document.get("error_recovery_policy_id", "default")
        if not isinstance(error_recovery_policy_id, str) or not error_recovery_policy_id.strip():
            raise ValueError(
                f"部署 {deployment_id} 的 error_recovery_policy_id 必须是非空字符串"
            )

        # P2.5: 故障隔离策略，默认为 global_stop（向后兼容）
        fault_policy_str = document.get("fault_policy", "global_stop")
        if fault_policy_str not in ("global_stop", "axis_isolation"):
            raise ValueError(
                f"部署 {deployment_id} 的 fault_policy 必须是 'global_stop' 或 'axis_isolation'"
            )
        fault_policy_value = 0 if fault_policy_str == "global_stop" else 1

        # 实时调度参数：属于主机，不属于设备。整块可选，缺省即"不做任何实时设置"。
        realtime = document.get("realtime")
        if realtime is not None and not isinstance(realtime, dict):
            raise ValueError(f"部署 {deployment_id} 的 realtime 必须是对象或 null")
        realtime = realtime or {}
        priority_present, realtime_priority = optional_positive_integer(
            realtime.get("scheduler_priority"),
            f"部署 {deployment_id} 的 realtime.scheduler_priority",
            99,
        )
        core_present, realtime_cpu_core = optional_non_negative_integer(
            realtime.get("cpu_core"),
            f"部署 {deployment_id} 的 realtime.cpu_core",
            65535,
        )
        realtime_required = realtime.get("required", False)
        if not isinstance(realtime_required, bool):
            raise ValueError(
                f"部署 {deployment_id} 的 realtime.required 必须是布尔值"
            )

        # 外部目标失活超时：0 与"未配置"同义，都走内置默认值——不做"永不超时"。
        timeout_present, external_target_timeout_ms = optional_non_negative_integer(
            document.get("external_target_timeout_ms"),
            f"部署 {deployment_id} 的 external_target_timeout_ms",
            600000,
        )
        if external_target_timeout_ms == 0:
            timeout_present = False

        # 外部目标的偏移上限（负载侧毫度）：|目标 - 当前实际位置| 超过它就把这一条
        # 目标丢掉，会话继续。0 与"未配置"同义，都走内置默认值（90°）——与上面那条
        # 超时同一个口径，不做"永不拒收"。
        #
        # 上限写死一个 3600° 的顶：这不是精度问题，是"这个数已经不是判据了"——
        # 十圈以上的偏移不可能来自跟随，只可能来自量纲错位，而量纲错位正是它要拦的。
        offset_present, external_target_max_offset_millidegrees = (
            optional_non_negative_integer(
                document.get("external_target_max_offset_millidegrees"),
                f"部署 {deployment_id} 的 external_target_max_offset_millidegrees",
                3600000,
            )
        )
        if external_target_max_offset_millidegrees == 0:
            offset_present = False

        # 报告历史副本保留份数。缺省即用默认值——绝大多数部署不需要显式写它，
        # 但"这个台架留多少轮证据"应当可以在部署里改，而不是重新编译。
        # 0 有意义（不留历史），因此这里不用 0 兼作"未配置"。
        archive_keep = document.get("report_archive_keep", DEFAULT_REPORT_ARCHIVE_KEEP)
        if isinstance(archive_keep, bool) or not isinstance(archive_keep, int):
            raise ValueError(
                f"部署 {deployment_id} 的 report_archive_keep 必须是整数"
            )
        if archive_keep < 0:
            raise ValueError(
                f"部署 {deployment_id} 的 report_archive_keep 不能为负"
            )

        raw_cycle = document.get("cycle_ns", 0)
        if isinstance(raw_cycle, bool) or not isinstance(raw_cycle, int) or raw_cycle < 0:
            raise ValueError(f"部署 {deployment_id} 的 cycle_ns 必须是非负整数")
        cycle_ns = raw_cycle

        values.append(
            {
                "id": deployment_id,
                "hostname": required_string(
                    document, "hostname", f"部署 {deployment_id}"
                ),
                "interface": required_string(
                    document, "ethercat_interface", f"部署 {deployment_id}"
                ),
                "management": management or "",
                "run_report_path": required_string(
                    document, "run_report_path", f"部署 {deployment_id}"
                ),
                "topology": topology_id,
                "operation_profile_ids": operation_profile_ids,
                "motion_profile_id": motion_profile_id,
                "error_recovery_policy_id": error_recovery_policy_id,
                "fault_policy": fault_policy_value,  # P2.5
                "realtime_priority_present": priority_present,
                "realtime_priority": realtime_priority,
                "realtime_cpu_core_present": core_present,
                "realtime_cpu_core": realtime_cpu_core,
                "realtime_required": realtime_required,
                "external_target_timeout_present": timeout_present,
                "external_target_timeout_ms": external_target_timeout_ms,
                "external_target_max_offset_present": offset_present,
                "external_target_max_offset_millidegrees": external_target_max_offset_millidegrees,
                "report_archive_keep": archive_keep,
                # 纯传感器会话的周期来源；有轴时为 0（以运行方案为准）。
                "cycle_ns": cycle_ns,
            }
        )
    return sorted(values, key=lambda item: item["id"])
