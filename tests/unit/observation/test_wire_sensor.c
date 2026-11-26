/*
 * 传感器样本线格式的往返测试。
 *
 * 为什么单独一条：传感器样本走的是新 kind，而 kind 的存在意义是"旧客户端遇到不认识
 * 的类型会响亮失败"。这条测试钉住三件事：往返一致、任何一处不自洽都拒绝、超限拒绝。
 *
 * 编译与运行（本机 MinGW 与 Pi 都适用；不依赖 SOEM）：
 *   gcc -std=c11 -O2 -Iinclude -o tmp/test_wire_sensor \
 *       tests/unit/observation/test_wire_sensor.c src/observation/wire.c
 *   ./tmp/test_wire_sensor
 */

#include "emaster/observation/wire.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;

static void check(bool condition, const char *name)
{
    if (!condition)
    {
        printf("不合格：%s\n", name);
        ++failures;
    }
}

int main(void)
{
    emaster_observation_wire_sensor_sample_t sample;
    emaster_observation_wire_sensor_sample_t decoded;
    uint8_t buffer[512];
    size_t written = 0U;
    size_t index;

    memset(&sample, 0, sizeof(sample));
    sample.publish_index = 42U;
    sample.cycle = 1234U;
    sample.monotonic_ns = 987654321U;
    sample.sensor_count = 2U;
    sample.sensors[0].position = 3U;
    sample.sensors[0].flags = EMASTER_OBSERVATION_WIRE_SENSOR_FLAG_VALID;
    sample.sensors[0].bytes = 48U;
    for (index = 0U; index < 48U; ++index)
    {
        sample.sensors[0].payload[index] = (uint8_t)(index + 1U);
    }
    sample.sensors[1].position = 4U;
    sample.sensors[1].flags = EMASTER_OBSERVATION_WIRE_SENSOR_FLAG_MISSING;
    sample.sensors[1].bytes = 0U;

    check(emaster_observation_wire_encode_sensor(&sample, buffer, sizeof(buffer), &written),
          "编码两条传感器");
    check(written == 56U + (8U + 48U) + (8U + 0U), "消息长度 = 头 + 条目");
    check(emaster_observation_wire_decode_sensor(buffer, written, &decoded), "解码回来");
    check(decoded.publish_index == sample.publish_index && decoded.cycle == sample.cycle &&
              decoded.monotonic_ns == sample.monotonic_ns,
          "时标字段一致");
    check(decoded.sensor_count == 2U, "条数一致");
    check(decoded.sensors[0].position == 3U && decoded.sensors[0].bytes == 48U &&
              memcmp(decoded.sensors[0].payload, sample.sensors[0].payload, 48U) == 0,
          "第一条载荷逐字节一致");
    check(decoded.sensors[1].position == 4U && decoded.sensors[1].bytes == 0U &&
              decoded.sensors[1].flags == EMASTER_OBSERVATION_WIRE_SENSOR_FLAG_MISSING,
          "第二条（缺失、零载荷）一致");

    /* 任何一处不自洽都必须拒绝，不做部分信任。 */
    buffer[3] = (uint8_t)EMASTER_OBSERVATION_WIRE_KIND_FRAME;
    check(!emaster_observation_wire_decode_sensor(buffer, written, &decoded),
          "kind 不对时拒绝");
    buffer[3] = (uint8_t)EMASTER_OBSERVATION_WIRE_KIND_SENSOR;
    check(!emaster_observation_wire_decode_sensor(buffer, written - 1U, &decoded),
          "长度短一字节时拒绝");
    check(!emaster_observation_wire_decode_sensor(buffer, 10U, &decoded), "长度不足头时拒绝");

    sample.sensors[0].bytes = EMASTER_OBSERVATION_WIRE_SENSOR_PAYLOAD_MAX + 1U;
    check(!emaster_observation_wire_encode_sensor(&sample, buffer, sizeof(buffer), &written),
          "载荷超限时拒绝编码");
    sample.sensors[0].bytes = 48U;

    sample.sensor_count = EMASTER_OBSERVATION_WIRE_MAX_SENSORS + 1U;
    check(!emaster_observation_wire_encode_sensor(&sample, buffer, sizeof(buffer), &written),
          "条数超限时拒绝编码");
    sample.sensor_count = 0U;
    check(emaster_observation_wire_encode_sensor(&sample, buffer, sizeof(buffer), &written) &&
              written == 56U,
          "零传感器是一条只有头的合法消息");

    if (failures != 0)
    {
        printf("失败 %d 项\n", failures);
        return 1;
    }
    printf("传感器样本线格式全部通过\n");
    return 0;
}
