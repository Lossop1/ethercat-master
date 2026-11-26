#ifndef EMASTER_MOTION_EXTERNAL_TARGET_BUFFER_H
#define EMASTER_MOTION_EXTERNAL_TARGET_BUFFER_H

/*
 * 外部目标缓冲区：**一个汇点，两条入口**。
 *
 * 入口一是命令口的文本动词 set_external_target（低频手工路径，只填位置与它那根轴的
 * 配置模式），入口二是设点通道的二进制记录（外部控制器按自己的频率送）。两条入口写
 * 同一份结构、同一把锁，周期回调只从这一处读——否则就得回答"回调到底该信谁"，而那个
 * 问题没有正确答案。
 *
 * 语义是**覆盖式最新值**：后到的整条记录覆盖先到的，没有队列、没有积压。所以主站只
 * 关心"最新那条有多旧"（last_update_ns），不关心客户端多久发一次——协议频率会变，
 * 不能写死。
 *
 * 单独成头，是因为它只依赖 pthread 与 stdint：设点通道要写它，而设点通道不该为此
 * 去拉总线层那一大串头文件。
 */

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

/* 能带的轴数上限。协议、缓冲区、设点记录三处同值。 */
#define EMASTER_EXTERNAL_TARGET_MAX_AXES 16U

typedef struct
{
    pthread_mutex_t mutex;
    /*
     * 目标量，按**本轴声明的量**落格：位置进 positions、速度进 velocities、
     * 力矩进 torques。文本动词与二进制记录都按这个规则写，周期回调按同一个
     * 声明读——不按模式号、也不按型号判断。
     */
    int32_t positions[EMASTER_EXTERNAL_TARGET_MAX_AXES];
    /*
     * 以下五组由设点通道写入，文本动词不碰它们——文本 verb 的那根轴写自己配置的模式，
     * 其余保持上次的值。
     *
     * kp / kd 今天不进输出路径：MIT 的增益由运行方案按设备档声明成固定值，每拍写进
     * 0x2013:1/2；客户端送来的这两个值只存不用，等出口口径定了再接（接之前要能回答
     * "在线改增益算不算改控制律"）。dq 与 tau 已经进输出路径：它们在「本轴声明的量」
     * 是速度/力矩时分别落 velocities、torques，由周期回调按同一个声明取。
     */
    int8_t  modes[EMASTER_EXTERNAL_TARGET_MAX_AXES];
    int32_t velocities[EMASTER_EXTERNAL_TARGET_MAX_AXES];
    int32_t torques[EMASTER_EXTERNAL_TARGET_MAX_AXES];
    int32_t kp[EMASTER_EXTERNAL_TARGET_MAX_AXES];
    int32_t kd[EMASTER_EXTERNAL_TARGET_MAX_AXES];
    /*
     * 冻结：主站自己把全部轴停在“冻结那一刻的实际位置”并保持使能，期间**不采纳**
     * 客户端送来的目标。用于“上位机与实际情况矛盾时由主站兜底”——机器人已经倒下，
     * 上游还在按站立姿态下发目标。
     *
     * 冻结与恢复都走命令口：`freeze` 冻住，`freeze off` 恢复。不采用“收到新目标就
     * 自动恢复”：那会让上游一次正常的下发悄悄解冻，与设计意图相反。
     */
    int      frozen;
    int32_t  frozen_positions[EMASTER_EXTERNAL_TARGET_MAX_AXES];
    /* 最新一条记录携带的客户端序号与客户端时标，原样存下，供丢包与年龄判定。 */
    uint64_t sequence;
    uint64_t client_time_ns;
    /* 主站自己的单调时钟，写入本条的时刻。超时判定用的是它，不是客户端的时标。 */
    uint64_t last_update_ns;
    size_t   axis_count;
    int      available;
} emaster_external_target_buffer_t;

#endif /* EMASTER_MOTION_EXTERNAL_TARGET_BUFFER_H */
