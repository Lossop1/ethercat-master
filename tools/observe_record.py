#!/usr/bin/env python3
"""运行记录器：把观测口的帧逐条写进文件，供事后回放。

文件格式（.emr，全部小端）：

  文件头 64 字节
    0   2  magic "ER"
    2   1  版本，当前 1
    3   1  保留，0
    4   2  header_bytes = 64
    6   2  axis_count
    8   8  started_monotonic_ns（主站时基）
    16  8  started_unix_ns（本机时间）
    24  32 部署 ID，UTF-8，不足补 0
  帧序列：与观测口完全相同的 FRAME 消息，一条接一条（自描述，带长度）
  结尾 20 字节
    0   2  magic "ET"
    2   1  版本
    3   1  flags，bit0 = 1 表示正常收尾
    4   8  frame_count
    12  8  end_unix_ns

没有结尾标记的文件视为**不完整**（记录器被杀、磁盘满等）。

为什么逐字节抄观测帧而不是自己定一套：解码器只有一份，主站、观测客户端、
回放工具读到的偏移永远一致；线格式升版本时这里只校验、不改布局。
"""
import argparse
import os
import re
import json
import socket
import struct
import sys
import threading
import time

FILE_MAGIC = b"ER"
TRAILER_MAGIC = b"ET"
FILE_VERSION = 1
FILE_HEADER = struct.Struct("<2sBBHHQQ32s8x")   # 64 字节（末尾 8 字节显式补齐）
TRAILER = struct.Struct("<2sBBQQ")              # 20 字节

WIRE_MAGIC = b"EO"
WIRE_HEADER_BYTES = 56
WIRE_AXIS_BYTES = 24


def default_obs_socket(deployment):
    return f"/tmp/emaster-{deployment}-obs.sock"


def default_cmd_socket(deployment):
    return f"/tmp/emaster-{deployment}.sock"


def frame_message(data):
    """校验一条观测消息是不是完整的 FRAME。是则返回其字节数，否则返回 0。"""
    if len(data) < WIRE_HEADER_BYTES or data[0:2] != WIRE_MAGIC:
        return 0
    if data[2] != 1:          # 线格式版本
        return 0
    if data[3] != 1:          # kind = FRAME
        return 0
    frame_bytes, axis_count = struct.unpack_from("<HH", data, 4)
    if axis_count < 1 or axis_count > 16:
        return 0
    if frame_bytes != WIRE_HEADER_BYTES + axis_count * WIRE_AXIS_BYTES:
        return 0
    if len(data) < frame_bytes:
        return 0
    return frame_bytes


def recv_exactly(sock, count):
    data = bytearray()
    while len(data) < count:
        chunk = sock.recv(count - len(data))
        if not chunk:
            return bytes(data)
        data.extend(chunk)
    return bytes(data)


def send_line(sock, text):
    sock.sendall(text.encode("ascii") + b"\n")


def recv_line(sock):
    data = bytearray()
    while True:
        ch = sock.recv(1)
        if not ch:
            return bytes(data)
        if ch == b"\n":
            return bytes(data)
        data.extend(ch)


def marker_path(deployment):
    return f"/tmp/emaster-{deployment}-recording.path"


def write_marker(deployment, path):
    """把"正在写的记录文件"告诉主站：主站发布报告时读它一次。

    原子替换：主站随时可能读，不能让它读到半截路径。
    """
    temporary = marker_path(deployment) + ".tmp"
    with open(temporary, "w", encoding="utf-8") as handle:
        handle.write(path + "\n")
    os.replace(temporary, marker_path(deployment))



SLOW_SENSOR_FLAG_VALID = 0x0001
SLOW_SENSOR_FLAG_STALE = 0x0002
SLOW_SENSOR_FLAG_MISSING = 0x0004


def _slow_status_fields(line):
    """把 status 的答复拆成 {轴: {字段: 值}}。

    只取监控关心的几个量；解析失败返回空 dict，让调用方跳过这一拍，
    不写半条记录。
    """
    result = {}
    for segment in line.split("|"):
        if not re.match(r"^a\d+:", segment):
            continue
        name, _, body = segment.partition(":")
        fields = {}
        for item in body.split(","):
            key, _, value = item.partition("=")
            if key and value:
                fields[key.strip()] = value.strip()
        result[name] = fields
    return result


def _slow_read_status(cmd_socket):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as handle:
        handle.settimeout(2.0)
        handle.connect(cmd_socket)
        send_line(handle, "status")
        return recv_line(handle).decode("ascii", "replace")


def _slow_read_sensors(obs_socket):
    """读一次 SENSOR；返回 [{position, flags, values}]，失败返回 []。"""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as handle:
        handle.settimeout(2.0)
        handle.connect(obs_socket)
        send_line(handle, "SENSOR")
        header = recv_exactly(handle, 56)
        if len(header) < 56:
            return []
        count = struct.unpack_from("<H", header, 6)[0]
        sensors = []
        for _ in range(count):
            entry = recv_exactly(handle, 8)
            if len(entry) < 8:
                break
            position, flags, nbytes, _reserved = struct.unpack("<HHHH", entry)
            payload = recv_exactly(handle, nbytes) if nbytes else b""
            values = None
            if nbytes >= 48:
                floats = struct.unpack_from("<11f", payload, 0)
                stamp = struct.unpack_from("<I", payload, 44)[0]
                values = {
                    "acc": [round(floats[0], 6), round(floats[1], 6), round(floats[2], 6)],
                    "gyr": [round(floats[3], 6), round(floats[4], 6), round(floats[5], 6)],
                    "quat": [round(floats[6], 6), round(floats[7], 6),
                             round(floats[8], 6), round(floats[9], 6)],
                    "temperature": round(floats[10], 2),
                    "system_time_ms": stamp,
                }
            sensors.append({"position": position, "flags": flags, "values": values})
        return sensors


def slow_loop(cmd_socket, obs_socket, path, hz, stop_event):
    """低频记录：电流/电压/温度与 IMU 数值。

    为什么不在 1 kHz 帧里做：这些量本来就来自慢速 SDO 与设备自己的采样，
    拉进实时帧既不增加信息量，又会让帧格式为设备差异反复升版。
    监控要的是"信息齐全且事后可查"，10–50 Hz 的旁路文件足够。
    """
    period = 1.0 / hz
    with open(path, "w", encoding="utf-8") as out:
        while not stop_event.is_set():
            started = time.monotonic()
            record = {"t_unix_ns": time.time_ns()}
            try:
                status = _slow_read_status(cmd_socket)
                axes = _slow_status_fields(status)
                if axes:
                    record["axes"] = axes
            except OSError:
                pass
            try:
                sensors = _slow_read_sensors(obs_socket)
                if sensors:
                    record["sensors"] = sensors
            except OSError:
                pass
            if len(record) > 1:
                out.write(json.dumps(record, ensure_ascii=False) + "\n")
                out.flush()
            elapsed = time.monotonic() - started
            stop_event.wait(max(0.0, period - elapsed))


def run(deployment, obs_socket, out_dir, flush_seconds, slow_hz=10.0):
    cmd_socket = default_cmd_socket(deployment)
    os.makedirs(out_dir, exist_ok=True)
    started_unix = time.time_ns()
    started_mono = time.monotonic_ns()
    stamp = time.strftime("%Y%m%dT%H%M%SZ", time.gmtime())
    path = os.path.join(out_dir, f"{deployment}-{stamp}.emr")

    # 观测口是请求/响应式：没有"订阅"动词，只能轮询 DUMP 取一段帧。
    # 环形缓冲 256 帧 = 256 ms，每 20 ms 取一次，留 10 倍余量。
    #
    # 连接要重试：主站在建会话前拉起本进程，那时观测口还没建。重试窗口 10 秒，
    # 覆盖"主站启动慢"的情况；超时仍连不上才报错退出。
    deadline = time.monotonic() + 10.0
    while True:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.connect(obs_socket)
            break
        except OSError:
            sock.close()
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.05)
    send_line(sock, "HEAD")
    reply = recv_line(sock).decode("ascii", "replace").strip()
    next_index = 0
    for field in reply.split("|"):
        if field.startswith("newest="):
            next_index = int(field[len("newest="):]) + 1

    axis_count = 0
    frame_count = 0
    last_flush = time.monotonic()
    out = open(path, "wb")
    out.write(b"\0" * FILE_HEADER.size)
    write_marker(deployment, os.path.abspath(path))

    slow_path = path + ".slow.jsonl"
    slow_stop = threading.Event()
    slow_thread = None
    if slow_hz > 0:
        slow_thread = threading.Thread(
            target=slow_loop,
            args=(cmd_socket, obs_socket, slow_path, slow_hz, slow_stop),
            daemon=True,
        )
        slow_thread.start()

    try:
        while True:
            send_line(sock, f"DUMP {next_index} 256")
            head = recv_exactly(sock, 24)
            if len(head) < 24 or head[0:2] != WIRE_MAGIC or head[3] != 2:
                break
            first_index = struct.unpack_from("<Q", head, 8)[0]
            count = struct.unpack_from("<I", head, 16)[0]
            frame_bytes = struct.unpack_from("<I", head, 20)[0]
            if count == 0:
                time.sleep(0.02)
                continue
            if axis_count == 0:
                axis_count = struct.unpack_from("<H", head, 6)[0]
            for _ in range(count):
                frame = recv_exactly(sock, frame_bytes)
                if len(frame) < frame_bytes:
                    raise ConnectionResetError
                out.write(frame)
            frame_count += count
            next_index = first_index + count
            if time.monotonic() - last_flush >= flush_seconds:
                out.flush()
                os.fsync(out.fileno())
                last_flush = time.monotonic()
    except (ConnectionResetError, BrokenPipeError):
        pass
    finally:
        sock.close()
        slow_stop.set()
        if slow_thread is not None:
            slow_thread.join(timeout=2.0)

    # 主站正常退出会删掉命令套接字；套接字还在说明进程没按正常路径收尾。
    clean = not os.path.exists(cmd_socket)
    out.seek(0)
    out.write(FILE_HEADER.pack(FILE_MAGIC, FILE_VERSION, 0, FILE_HEADER.size,
                               axis_count, started_mono, started_unix,
                               deployment.encode("utf-8")[:32]))
    # 头写完后必须回到文件尾，否则结尾标记会盖掉第一帧。
    out.seek(0, os.SEEK_END)
    out.write(TRAILER.pack(TRAILER_MAGIC, FILE_VERSION, 1 if clean else 0,
                           frame_count, time.time_ns()))
    out.flush()
    os.fsync(out.fileno())
    out.close()

    if not clean:
        marked = path + ".incomplete"
        os.replace(path, marked)
        path = marked
    # 收尾后把最终文件名再写一次：不完整的那份会被改名，报告要指向真实存在的文件。
    write_marker(deployment, os.path.abspath(path))
    print(f"记录完成：{path}（{frame_count} 帧，轴数 {axis_count}，"
          f"{'正常收尾' if clean else '不完整'}）")


def inspect(path):
    with open(path, "rb") as handle:
        head = handle.read(FILE_HEADER.size)
        if len(head) < FILE_HEADER.size:
            print("文件头不完整")
            return 1
        magic, version, _rsv, header_bytes, axis_count, mono, unix, dep = \
            FILE_HEADER.unpack(head)
        if magic != FILE_MAGIC or version != FILE_VERSION:
            print("不是运行记录文件")
            return 1
        size = os.path.getsize(path)
        handle.seek(-TRAILER.size, os.SEEK_END)
        tail = handle.read(TRAILER.size)
        complete = tail[0:2] == TRAILER_MAGIC and (tail[3] & 1) == 1 if len(tail) == TRAILER.size else False
        print(f"部署={dep.rstrip(b'\0').decode('utf-8', 'replace')} 轴数={axis_count} "
              f"字节={size} 开始={unix} 完整={'是' if complete else '否'}")
    return 0


def main():
    parser = argparse.ArgumentParser(description="把观测口的数据写成运行记录文件")
    parser.add_argument("--deployment", help="部署 ID；用于推套接字与文件默认名")
    parser.add_argument("--obs-socket", help="直接给观测套接字路径")
    parser.add_argument("--out-dir", default="runtime/recordings", help="记录目录")
    parser.add_argument("--flush-seconds", type=float, default=1.0,
                        help="多久刷一次盘；崩溃最多丢这么久")
    parser.add_argument(
        "--slow-hz",
        type=float,
        default=10.0,
        help="慢速监控采样频率（电流/电压/温度 + IMU），0 关闭；默认 10 Hz",
    )
    parser.add_argument("--inspect", metavar="FILE", help="只读检查一个记录文件")
    args = parser.parse_args()

    if args.inspect:
        sys.exit(inspect(args.inspect))
    if not args.deployment and not args.obs_socket:
        parser.error("给 --deployment 或 --obs-socket")
    deployment = args.deployment or "default"
    obs_socket = args.obs_socket or default_obs_socket(deployment)
    run(deployment, obs_socket, args.out_dir, args.flush_seconds, args.slow_hz)


if __name__ == "__main__":
    main()
