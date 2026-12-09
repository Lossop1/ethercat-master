#define _GNU_SOURCE

#include "console.h"
#include "emaster/audit/run_report.h"
#include "emaster/bus/command_socket_path.h"
#include "emaster/bus/control_session.h"
#include "emaster/cli.h"
#include "emaster/cli/deployment_for_host.h"
#include "emaster/cli/option_match.h"
#include "emaster/config/runtime_config.h"
#include "emaster/config/runtime_config_load.h"
#include "emaster/messages.h"
#include "emaster/motion/relative_position.h"
#include "emaster/setpoint/server.h"

#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/*
 * 周期线程的实时调度参数（SCHED_FIFO 优先级、绑核编号）不再写在这里，改由部署配置
 * 声明——它们属于主机，不属于设备，换一台机器就要重挑。台架当前的取值与依据：
 *
 * 优先级 80 是 EtherCAT 主站的常见选择，高于驱动中断（通常 50-60），低于看门狗
 * （通常 90+）。
 *
 * 绑核 11：台架实测（2026-09-15，12 核）CPU 0 承担了 33% 的硬中断（arch_timer
 * 一项就 156 万次），管理网卡 enp97s0 的中断 100% 落在 CPU 0；CPU 11 算力 984
 * （2.5 GHz，与 CPU 0 的 1024 同级）而中断占比仅 1.3%。对"别的核上有 CPU 竞争者"
 * 这类干扰，改绑 CPU 11 是决定性的：同一剂量的 SCHED_FIFO 90 压载打在 CPU 0 上时，
 * 绑 0 的周期线程 1.7 s 就死（status=19），绑 11 的两轮都跑满（wkc_no_frame_count=0，
 * send_lateness 最大 29.3 µs）。
 *
 * 但这不构成"原来的病因是中断打在周期核上"的证据，那条因果链已被证伪：管理面轮询
 * 照样打死绑 11 的周期线程（23.1 s，status=16，send_lateness 冲到 399 µs），而此时
 * 中断亲和全程没动——enp49s0-0 仍在 CPU 4、enp97s0-0 仍在 CPU 0，CPU 11 又只有一个
 * 退出时延为 0 的空闲态。机制尚未确定，不要引用。
 */

/*
 * 运行记录器由主站拉起：环境变量 EMASTER_RECORDER 给一条命令前缀，主站在建会话前
 * exec 它，并带上本次部署 ID 与记录目录。
 *
 * 为什么用环境变量而不是写死的程序名：记录器是独立进程（可能还是 Python 脚本），
 * 它的位置随部署形态变。写死路径等于把"设备无关"换成"只有这台机器能跑"；不给这个
 * 变量就不拉起，默认行为与没有记录器时完全一致。
 *
 * 子进程不等：它靠观测口的存在与消失判断会话起止，主站退出后它自己收尾。父进程把
 * SIGCHLD 置为忽略，避免僵尸。
 */
static void spawn_recorder(const char *deployment_id) {
    const char *recorder = getenv("EMASTER_RECORDER");
    const char *directory;
    char command[512];
    pid_t pid;

    if (recorder == NULL || recorder[0] == '\0' || deployment_id == NULL) {
        return;
    }
    directory = getenv("EMASTER_RECORDINGS_DIR");
    if (directory == NULL || directory[0] == '\0') {
        directory = "runtime/recordings";
    }
    if (snprintf(command, sizeof(command), "%s --deployment %s --out-dir %s",
                 recorder, deployment_id, directory) >= (int)sizeof(command)) {
        fprintf(stderr, "[记录] EMASTER_RECORDER 太长，未拉起记录器\n");
        return;
    }
    pid = fork();
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) {
        (void)signal(SIGCHLD, SIG_IGN);
        fprintf(stderr, "[记录] 已拉起记录器：%s\n", command);
    } else {
        fprintf(stderr, "[记录] 拉起记录器失败（fork 返回 %d）\n", (int)pid);
    }
}

static volatile sig_atomic_t stop_requested = 0;

static void request_stop(int signal_number) {
    (void)signal_number;
    stop_requested = 1;
}

static bool application_stop_requested(void *user_data) {
    (void)user_data;
    return stop_requested != 0;
}

/*
 * 运行标记：一个部署同时只能有一个主站实例，并且"上一轮是怎么结束的"要能看出来。
 *
 * 两件事用一个文件做：
 *   1. 独占锁（flock）：第二个实例启动时拿不到锁，直接报错退出。没有这一条，
 *      第二个实例会把第一个的套接字 unlink 掉，第一个还在跑却没人连得上。
 *   2. 标记内容：启动时写入 pid 与时间；正常退出时由 atexit 删除。启动时若已经
 *      存在且有内容，说明上一轮没走正常退出（崩溃、被 kill -9、断电），这时候
 *      必须明说，否则用户会把上一轮留下的报告当成这一轮的。
 *
 * 放在报告的同一目录：那里本来就是"这一轮运行过"的落点，读写权限与生命周期一致。
 * 崩溃时文件留在原地——那正是要留下的证据；下一次启动会覆盖它。
 */
static int running_marker_fd = -1;
static char running_marker_path[PATH_MAX];

static void running_marker_release(void) {
    if (running_marker_fd >= 0) {
        (void)unlink(running_marker_path);
        (void)close(running_marker_fd);
        running_marker_fd = -1;
    }
}

/* 返回 1 = 拿到锁；0 = 已被别的实例占用；-1 = 路径不可用（不阻塞启动）。 */
static int running_marker_acquire(const char *report_path, bool *previous_unclean) {
    const char *slash;
    size_t dir_length;
    char buffer[128];
    ssize_t content;

    if (previous_unclean != NULL) {
        *previous_unclean = false;
    }
    if (report_path == NULL) {
        return -1;
    }
    slash = strrchr(report_path, '/');
    dir_length = (slash == NULL) ? 0U : (size_t)(slash - report_path);
    if (dir_length == 0U) {
        (void)snprintf(running_marker_path, sizeof(running_marker_path), "%s.running",
                       report_path);
    } else {
        (void)snprintf(running_marker_path, sizeof(running_marker_path), "%.*s/%s.running",
                       (int)dir_length, report_path, slash + 1);
    }
    running_marker_fd = open(running_marker_path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (running_marker_fd < 0) {
        return -1;
    }
    if (flock(running_marker_fd, LOCK_EX | LOCK_NB) != 0) {
        (void)close(running_marker_fd);
        running_marker_fd = -1;
        return 0;
    }
    content = read(running_marker_fd, buffer, sizeof(buffer) - 1U);
    if (content > 0 && previous_unclean != NULL) {
        *previous_unclean = true;
    }
    if (ftruncate(running_marker_fd, 0) != 0) {
        /* 写不进去不影响锁的语义；标记内容只是辅助信息。 */
    }
    (void)lseek(running_marker_fd, 0, SEEK_SET);
    (void)dprintf(running_marker_fd, "pid=%ld\n", (long)getpid());
    return 1;
}


/*
 * 客户端失活超时：外部目标超过此时间未更新则切换到保持模式（HOLD）。
 * 默认 200 ms = 200 个 1 kHz 周期；P2.1 判据要求客户端断开后进入受控停止。
 * 部署配置给了就按配置走（external_target_timeout_ms），没给就是这个默认值。
 * 由 main 在启动时赋值一次，此后只读——position_target_source 每个周期读它。
 */
#define EMASTER_EXTERNAL_TARGET_TIMEOUT_DEFAULT_NS  UINT64_C(200000000)

/*
 * 断供之后写什么：目标通道收的是位置就保持，收的是速度或力矩就写 0。
 *
 * 由 main 在会话计划建好后按**运行方案声明的量**判定一次（不是按模式号，也不在实时
 * 路径上比字符串），此后只读——position_target_source 每周期读它。
 *
 * 这个开关只有一处作用，但缺了它就不安全：位置模式下"没有外部目标"可以保持上一周期
 * 的位置（轴停在那儿不动）；速度模式下同样处理等于"继续按上一条速度跑"，力矩模式下
 * 等于"继续输出上一条力矩"——客户端失联之后轴会一直跑、一直出力。所以这两种一律写 0。
 *
 * **一个开关够用，是因为一个部署里的所有轴共用同一个模式对象**：session_plan.c 的
 * find_operation_mode 只按运行方案的 selected_mode_id 取一个模式，循环里每一轴拿到的
 * 是同一个指针。所以第 0 轴答得了全体——这里不是"只看第一轴"的将就。混着两种量的部署
 * 在配置层就构造不出来；真构造出来了，这个判断也该跟着改成逐轴。
 */
static bool external_target_zero_on_loss = false;

/*
 * 这个部署有没有外部目标可给。回零（模式 6）没有周期目标，整条外部目标通道
 * 与设点口都不建。同样在会话计划建好后判定一次，此后只读。
 */
static bool plan_has_cyclic_targets = false;

static uint64_t external_target_timeout_ns = EMASTER_EXTERNAL_TARGET_TIMEOUT_DEFAULT_NS;

/*
 * 这里原先放着两个毫度常量（外部目标路径的跟随误差上限与单步限幅），都已删除。
 * 它们的去处不同，值得记一笔：
 *   - 单步限幅比的是相邻两条目标的差，与客户端发送频率绑定，主站不再判它；
 *   - 跟随误差上限在这条路径上从来没有生效过（阈值只由运动方案路径写入）；
 *   - 取而代之的只有一条：目标离实际位置太远就拒收，上限逐轴取自运行时的
 *     608F/6091 读回值，在 session_setup.c 里折算，不在这个文件里。
 */

/* 外部目标双缓冲区：命令线程写入，周期回调读取，互斥锁保护。 */
static emaster_external_target_buffer_t external_target_buffer = {
    .mutex = PTHREAD_MUTEX_INITIALIZER
};

/*
 * 每轴声明的"本模式的目标量"。回调按它从缓冲区里挑数组：位置取 positions、
 * 速度取 velocities、力矩取 torques。
 *
 * 不按模式号、也不按型号判断——量来自运行方案对设备事实的声明（quantity），
 * 与判据、断供行为的出处是同一个。写死模式号会在换厂商的驱动器上指错量。
 */
static emaster_mode_quantity_t axis_quantities[EMASTER_EXTERNAL_TARGET_MAX_AXES];

/*
 * 设点通道（只写套接字）的开关，默认关。取值集合与另两个开关一致。
 *
 * 默认关是交付面的要求：不开这条通道时，主站的行为与加装之前逐字一致，多出来的
 * 只有一个套接字文件。外部控制器要连它，得由部署方显式打开。
 *
 * 不用 session_internal.h 的 emaster_soem_env_flag_enabled：那是总线层的内部头，
 * 而这里是应用层。为了十行判断把 SOEM 的私有边界拉到应用里不值得，两边取值集合
 * 要一致，改动时一起改。
 */
static bool setpoint_channel_enabled(void)
{
    const char *value = getenv("EMASTER_SETPOINT");

    if (value == NULL)
    {
        return false;
    }
    return strcmp(value, "1") == 0 || strcmp(value, "on") == 0 || strcmp(value, "ON") == 0 ||
           strcmp(value, "true") == 0 || strcmp(value, "TRUE") == 0 ||
           strcmp(value, "yes") == 0 || strcmp(value, "YES") == 0;
}

/*
 * 实时位置目标源回调：每个周期被主站调用以获取位置目标。
 *
 * 模式：
 * - 如果 buf->available == 1 且未超时：从 buf->positions 读取
 * - 外部目标超时后：保持上一周期位置（HOLD）
 * - 从未收到过外部目标：保持首拍记下的初始位置（不动，也不跑演示波形）
 *
 * user_data 指向 emaster_external_target_buffer_t，由 main 注入。
 */
static emaster_position_target_source_result_t position_target_source(
    uint64_t cycle,
    const emaster_control_session_axis_result_t *axes,
    size_t axis_count,
    emaster_axis_target_t *targets,
    size_t target_capacity,
    void *user_data)
{
    emaster_external_target_buffer_t *buf = (emaster_external_target_buffer_t *)user_data;
    size_t i;
    static int32_t initial_positions[EMASTER_EXTERNAL_TARGET_MAX_AXES] = {0};
    static int initialized = 0;
    static int last_mode = -1;

    (void)cycle;
    (void)target_capacity;

    /* 首次调用：记录每个轴的初始位置 */
    if (!initialized) {
        for (i = 0; i < axis_count && i < EMASTER_EXTERNAL_TARGET_MAX_AXES; i++) {
            initial_positions[i] = axes[i].actual_position;
        }
        initialized = 1;
        fprintf(stderr, "[INIT] Initial positions:");
        for (i = 0; i < axis_count && i < EMASTER_EXTERNAL_TARGET_MAX_AXES; i++) {
            fprintf(stderr, " [%zu]=%d", i, initial_positions[i]);
        }
        fprintf(stderr, "\n");
    }

    /* 检查是否有外部目标可用（加锁保护），同时检查超时 */
    int has_external_targets = 0;
    if (buf != NULL) {
        pthread_mutex_lock(&buf->mutex);
        has_external_targets = buf->available;
        if (has_external_targets) {
            struct timespec now_ts;
            if (clock_gettime(CLOCK_MONOTONIC, &now_ts) == 0) {
                uint64_t now_ns = (uint64_t)now_ts.tv_sec * UINT64_C(1000000000) +
                                  (uint64_t)now_ts.tv_nsec;
                if (buf->last_update_ns > 0 &&
                    now_ns - buf->last_update_ns > external_target_timeout_ns) {
                    buf->available = 0;
                    has_external_targets = 0;
                }
            }
            if (has_external_targets) {
                for (i = 0; i < axis_count && i < EMASTER_EXTERNAL_TARGET_MAX_AXES; i++) {
                    /*
                     * 冻结：主站不再采纳客户端目标，期间由主站给值。
                     *
                     * 主量按该轴声明的量给：位置轴钉在冻结那一刻的实际位置；速度轴与
                     * 力矩轴给 0（停 / 不出力）——把位置计数塞进速度或力矩的目标格，
                     * 在 CSV 下就是一条巨速指令。CST 下零力矩不保持位置（位置环不工作），
                     * 这一点属于该模式本身的限制，不是这里能补的。
                     *
                     * 前馈必须显式写 0 并置 present：写 present=false 只是“这一拍不更新”，
                     * 过程映像里仍是冻结前那个非零力矩/速度，下一拍照旧发出去。
                     * Kp/Kd 不给，沿用冻结前最后一条（MIT 保持刚度靠它）。
                     */
                    if (buf->frozen) {
                        switch (axis_quantities[i]) {
                        case EMASTER_MODE_QUANTITY_VELOCITY:
                        case EMASTER_MODE_QUANTITY_TORQUE:
                            targets[i].value = 0;
                            break;
                        case EMASTER_MODE_QUANTITY_POSITION:
                        case EMASTER_MODE_QUANTITY_NONE:
                        default:
                            targets[i].value = buf->frozen_positions[i];
                            break;
                        }
                        targets[i].torque = 0;
                        targets[i].torque_present = true;
                        targets[i].velocity = 0;
                        targets[i].velocity_present = true;
                        targets[i].kp = 0;
                        targets[i].kd = 0;
                        targets[i].kp_present = false;
                        targets[i].kd_present = false;
                        continue;
                    }
                    /*
                     * 这一格装的是"本轴的目标量"，不是恒定的位置：CSV 装速度、
                     * CST 装力矩。以前这里恒取 positions，于是 CSV 部署下客户端
                     * 送来的 q 被当成目标速度写进 0x60FF，真正的 dq 没人读。
                     */
                    switch (axis_quantities[i]) {
                    case EMASTER_MODE_QUANTITY_VELOCITY:
                        targets[i].value = buf->velocities[i];
                        break;
                    case EMASTER_MODE_QUANTITY_TORQUE:
                        targets[i].value = buf->torques[i];
                        break;
                    case EMASTER_MODE_QUANTITY_POSITION:
                    case EMASTER_MODE_QUANTITY_NONE:
                    default:
                        targets[i].value = buf->positions[i];
                        break;
                    }
                    /* 第二量：0x6071。写不写由运行方案的声明决定，这里只管"有"。 */
                    targets[i].torque = buf->torques[i];
                    targets[i].torque_present = true;
                    /*
                     * MIT 的另外三个量。
                     *
                     * Kp/Kd 用 0 表示"这一拍没给"：MIT 下写 0 等于把刚度撤掉，
                     * 而验收第一步要求"四量全零时行为与现在一模一样"，所以 0 不能
                     * 当成指令写下去，只能沿用运行方案里的固定值。速度前馈没有这个
                     * 歧义（0 就是不加前馈），照常下发。
                     */
                    targets[i].velocity = buf->velocities[i];
                    targets[i].velocity_present = true;
                    targets[i].kp = buf->kp[i];
                    targets[i].kd = buf->kd[i];
                    targets[i].kp_present = buf->kp[i] != 0;
                    targets[i].kd_present = buf->kd[i] != 0;
                }
            }
        }
        pthread_mutex_unlock(&buf->mutex);
    }

    if (has_external_targets) {
        if (last_mode != 1) {
            fprintf(stderr, "[MODE] Switched to EXTERNAL control\n");
            last_mode = 1;
        }
    } else if (external_target_zero_on_loss) {
        /*
         * C2：速度与力矩模式下 HOLD 不是安全选择——session_target.c 的 HOLD 分支直接
         * 放行（"保持上一周期目标"），在速度里就是"继续按上一条速度跑"，在力矩里就是
         * "继续输出上一条力矩"。客户端失联之后轴会一直跑、一直出力。所以空闲与超时都
         * 写 0，并显式返回 UPDATED。
         */
        if (last_mode != 3) {
            fprintf(stderr, "[MODE] Velocity/torque mode: idle, outputting zero\n");
            last_mode = 3;
        }
        for (i = 0; i < axis_count && i < EMASTER_EXTERNAL_TARGET_MAX_AXES; i++) {
            targets[i].value = 0;
            /* 力矩与速度一样：失联后不能继续输出上一条，必须归零。 */
            targets[i].torque = 0;
            targets[i].torque_present = true;
            /* 失联时不改增益：沿用运行方案里的固定值。 */
            targets[i].velocity_present = false;
            targets[i].kp_present = false;
            targets[i].kd_present = false;
        }
        return EMASTER_POSITION_TARGET_SOURCE_UPDATED;
    } else if (last_mode == 1) {
        /* 刚从外部模式切出：超时或客户端断开，保持上一周期目标 */
        fprintf(stderr, "[MODE] External target timeout — holding position\n");
        last_mode = 2;
        return EMASTER_POSITION_TARGET_SOURCE_HOLD;
    } else if (last_mode == 2) {
        /* 持续保持中 */
        return EMASTER_POSITION_TARGET_SOURCE_HOLD;
    } else {
        /* 从未收到过外部目标：保持初始位置，不运行 demo。
         * demo 正弦波需要通过外部客户端显式启动，避免主站启动时自动驱动电机。 */
        if (last_mode != 0) {
            fprintf(stderr, "[MODE] Idle (no external input, holding initial position)\n");
            last_mode = 0;
        }
        for (i = 0; i < axis_count && i < EMASTER_EXTERNAL_TARGET_MAX_AXES; i++) {
            targets[i].value = initial_positions[i];
            targets[i].torque = 0;
            targets[i].torque_present = true;
            targets[i].velocity_present = false;
            targets[i].kp_present = false;
            targets[i].kd_present = false;
        }
        return EMASTER_POSITION_TARGET_SOURCE_UPDATED;
    }

    return EMASTER_POSITION_TARGET_SOURCE_UPDATED;
}

/*
 * P1.1/P1.2: 锁定内存页，并按部署声明把调用线程切换到 SCHED_FIFO + 绑核。
 * 必须在 emaster_soem_control_session 之前调用（此后创建的线程继承本线程的调度
 * 策略与亲和掩码），也必须在此之前没有任何别的线程被创建。
 *
 * 返回值：true 表示可以继续进入 OP，false 表示必须中止。中止与否不取决于某一步
 * 有没有失败，而取决于部署声明的 realtime.required：
 *
 * - required 为真：任何一步失败都中止。"以为自己绑上了其实没绑"是计时类实验里
 *   最贵的一种错——它不产生报错，只让抖动变大，整轮数据悄悄作废。
 * - required 为假（缺省）：失败如实打到 stderr 后继续运行。未绑定的进程照样能跑，
 *   只是不保证时序；调用方要判断"这一轮到底绑上没有"，看报告的 thread_schedstat
 *   （里面每个线程都有 policy、prio 和 cpus_allowed，是内核的实况，不是自述）。
 *
 * 三条措施彼此独立，一条失败不影响其余两条执行——把能生效的都生效，再统一决定
 * 是中止还是继续。
 */
static bool install_rt_primitives(const emaster_deployment_config_t *deployment)
{
    struct sched_param param;
    cpu_set_t cpuset;
    bool failed = false;

    /* mlockall 不受 realtime 块控制：绑不绑核、设不设优先级，控制周期都不该被换页打断。 */
    if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        perror("mlockall");
        failed = true;
    }

    if (deployment->has_realtime_priority) {
        memset(&param, 0, sizeof(param));
        param.sched_priority = deployment->realtime_priority;
        if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &param) != 0) {
            perror("pthread_setschedparam");
            fprintf(stderr, "[RT] SCHED_FIFO 优先级 %d 未生效\n",
                    deployment->realtime_priority);
            failed = true;
        }
    }

    if (deployment->has_realtime_cpu_core) {
        const int32_t requested_core = deployment->realtime_cpu_core;

        /* CPU_SET 对 >= CPU_SETSIZE 的下标是越界写，不是返回错误，先挡住。 */
        if (requested_core < 0 || requested_core >= CPU_SETSIZE) {
            fprintf(stderr, "[RT] CPU 核编号 %d 超出可表示范围（0..%d），未绑定\n",
                    (int)requested_core, (int)(CPU_SETSIZE - 1));
            failed = true;
        } else {
            const size_t core = (size_t)requested_core;

            CPU_ZERO(&cpuset);
            CPU_SET(core, &cpuset);
            if (pthread_setaffinity_np(pthread_self(), sizeof(cpuset), &cpuset) != 0) {
                perror("pthread_setaffinity_np");
                fprintf(stderr, "[RT] 绑定 CPU %zu 未生效（该核可能不存在或不被允许）\n",
                        core);
                failed = true;
            }
        }
    }

    if (!failed) {
        if (deployment->has_realtime_priority || deployment->has_realtime_cpu_core) {
            /* 两个字段各说各的实况：只声明优先级时不能只报"已应用 SCHED_FIFO"，
             * 那样读的人会以为亲和也配好了。没声明的项写成"未声明"。 */
            char priority_text[48];
            char affinity_text[48];

            if (deployment->has_realtime_priority) {
                (void)snprintf(priority_text, sizeof(priority_text), "SCHED_FIFO %d",
                               (int)deployment->realtime_priority);
            } else {
                (void)snprintf(priority_text, sizeof(priority_text), "未声明");
            }
            if (deployment->has_realtime_cpu_core) {
                (void)snprintf(affinity_text, sizeof(affinity_text), "CPU %d",
                               (int)deployment->realtime_cpu_core);
            } else {
                (void)snprintf(affinity_text, sizeof(affinity_text), "未声明");
            }
            fprintf(stderr, "[RT] 已应用：mlockall；调度 %s；亲和 %s\n", priority_text,
                    affinity_text);
        } else {
            /* 没声明任何实时参数不是失败，但必须说出来：报告里的 thread_schedstat
             * 会显示 policy=0 且亲和掩码是全集，别让人以为那是没配好。 */
            fprintf(stderr, "[RT] 部署未声明实时参数，仅锁定内存，不设置调度策略与亲和\n");
        }
        return true;
    }

    if (deployment->realtime_required) {
        fprintf(stderr, "[RT] 部署 %s 声明 realtime.required=true，实时参数未全部生效，"
                        "拒绝进入 OP\n", deployment->deployment_id);
        return false;
    }
    fprintf(stderr, "[RT] 警告：实时参数未全部生效，按 realtime.required=false 继续运行。"
                    "本轮时序数据不可用于比较——报告的 thread_schedstat 会显示各线程的"
                    "实际 policy/prio/cpus_allowed\n");
    return true;
}

static bool install_signal_handlers(void) {
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_handler = request_stop;
    if (sigemptyset(&action.sa_mask) != 0) {
        return false;
    }
    return sigaction(SIGINT, &action, NULL) == 0 && sigaction(SIGTERM, &action, NULL) == 0;
}

/*
 * 在当前主机上查找唯一匹配的部署配置。
 * 若找到多个匹配，返回 NULL 并输出候选配置列表到 stderr。
 */
static void print_usage(FILE *out, const char *program)
{
    fprintf(out, "用法：%s [--config-dir <目录>] [--deployment <部署ID>]\n", program);
    fprintf(out, "  --config-dir：运行时配置目录，默认 config-runtime\n");
    fprintf(out, "  --deployment：显式指定部署配置ID；不给则按当前主机名匹配\n");
    fprintf(out, "  --help：打印本说明后退出\n");
    fprintf(out, "  --version：打印版本号后退出\n");
    fprintf(out, "注意：运行参数由部署配置决定，不接受参数覆盖\n");
}

int main(int argc, char **argv) {
    const emaster_deployment_config_t *deployment;
    emaster_session_axis_plan_t *plan_axes;
    emaster_session_sensor_plan_t *plan_sensors = NULL;
    size_t sensor_capacity = 0U;
    emaster_session_plan_t plan;
    emaster_control_session_axis_result_t *results;
    emaster_control_session_report_t report;
    emaster_control_session_callbacks_t callbacks;
    emaster_setpoint_server_t *setpoint_server = NULL;
    emaster_setpoint_stats_t setpoint_stats;
    emaster_session_plan_status_t plan_status;
    emaster_control_session_status_t session_status;
    bool report_published;
    size_t axis_capacity;
    char resolved_report_path[EMASTER_REPORT_PATH_CAPACITY];

    /*
     * --help 与 --version 先处理，二者都不起会话。
     *
     * 不带参数是 master 的默认流程（按当前主机名匹配部署并起会话），所以这里不把
     * "无参数出帮助"当默认 —— 那是标准里写明豁免的情形。
     */
    switch (emaster_cli_info(argc, argv)) {
    case EMASTER_CLI_HELP:
        print_usage(stdout, argv[0]);
        return 0;
    case EMASTER_CLI_VERSION:
        emaster_cli_print_version("emaster-master");
        return 0;
    default:
        break;
    }

    /*
     * 解析命令行参数。
     *
     * 配置在运行时从文件加载，所以多了一件事：这些文件在哪。默认取当前目录下的
     * config-runtime/，用 --config-dir 覆盖。其余行为不变 —— 给 --deployment 就按
     * ID 查，不给就按当前主机名匹配。
     *
     * 主机名匹配在配置外置之后才有了实际用处：第三方把自己的主机名写进部署档即可，
     * 不需要重编译。以前它匹配的是一个编译期常量。
     */
    {
        const char *config_directory = "config-runtime";
        const char *requested_deployment = NULL;
        int argument_index;
        bool bad_usage = false;

        for (argument_index = 1; argument_index < argc && !bad_usage; ++argument_index) {
            const char *argument = argv[argument_index];
            const char *next = (argument_index + 1 < argc) ? argv[argument_index + 1] : NULL;
            const char *value = NULL;
            bool consumed_next = false;
            emaster_cli_option_result_t result;

            /*
             * 主站没有位置参数，所以 `--` 之后还有东西就是用法错误。
             * 单独一个 `--` 是空操作，认下来。
             */
            if (strcmp(argument, "--") == 0) {
                bad_usage = argument_index + 1 < argc;
                break;
            }

            result = emaster_cli_option_match(argument, "--config-dir", next, &value, &consumed_next);
            if (result == EMASTER_CLI_OPTION_VALUE) {
                config_directory = value;
            } else if (result == EMASTER_CLI_OPTION_MISSING) {
                bad_usage = true;
                break;
            } else {
                result = emaster_cli_option_match(argument, "--deployment", next, &value,
                                                  &consumed_next);
                if (result == EMASTER_CLI_OPTION_VALUE) {
                    requested_deployment = value;
                } else if (result == EMASTER_CLI_OPTION_MISSING) {
                    bad_usage = true;
                    break;
                } else {
                    bad_usage = true;
                    break;
                }
            }
            if (consumed_next) {
                ++argument_index;
            }
        }
        if (bad_usage) {
            print_usage(stderr, argv[0]);
            return 2;
        }
        if (!emaster_runtime_config_load(config_directory)) {
            fprintf(stderr, "错误：无法从 '%s' 加载运行时配置\n", config_directory);
            return 1;
        }
        if (requested_deployment != NULL) {
            deployment = emaster_deployment_config_by_id(requested_deployment);
        } else {
            deployment = emaster_cli_deployment_for_host("emaster-master", NULL);
            if (deployment == NULL) {
                /* 共享实现已输出原因与下一步 */
                return 1;
            }
        }
    }
    if (deployment == NULL) {
        fprintf(stderr, "错误：未找到匹配的部署配置\n");
        fprintf(stderr, "可用的部署配置：\n");
        for (size_t i = 0U; i < emaster_deployment_config_count(); ++i) {
            const emaster_deployment_config_t *cfg = emaster_deployment_config_at(i);
            if (cfg != NULL) {
                fprintf(stderr, "  %s", cfg->deployment_id);
                if (cfg->hostname != NULL) {
                    fprintf(stderr, " (主机=%s)", cfg->hostname);
                }
                fprintf(stderr, "\n");
            }
        }
        return 2;
    }

    if (!install_signal_handlers()) {
        fputs(emaster_text(EMASTER_TEXT_CONTROL_SESSION_SIGNAL_FAILED), stderr);
        return 1;
    }

    /*
     * 运行标记与单实例锁。位置在信号处理之后、建会话之前：那之前的失败与"这一轮
     * 能不能跑"无关，不必留痕；此后任何退出路径都走 atexit，只有崩溃才留下标记。
     */
    {
        bool previous_unclean = false;
        int marker = running_marker_acquire(deployment->run_report_path, &previous_unclean);

        if (marker == 0) {
            fprintf(stderr, "错误：这个部署已有主站实例在运行（%s 被占用）\n",
                    running_marker_path);
            fputs("先停掉那个实例，或换一个 --deployment。\n", stderr);
            return 1;
        }
        if (marker == 1) {
            if (previous_unclean) {
                fprintf(stderr,
                        "[警告] 上一轮主站没有正常退出：%s 没有被清理。"
                        "上一次的报告可能不是这一轮的，看报告里的 generated_at_utc。\n",
                        running_marker_path);
            }
            (void)atexit(running_marker_release);
        }
    }

    /*
     * 记录器在建会话之前拉起：它自己会重试连接观测口，所以先起后起都不会丢开头。
     */
    spawn_recorder(deployment->deployment_id);
    if (deployment->topology == NULL) {
        fprintf(stderr, "错误：部署配置 '%s' 未指定拓扑\n", deployment->deployment_id);
        return 1;
    }
    axis_capacity = deployment->topology->slave_count;
    sensor_capacity = deployment->topology->sensor_count;
    /* 0 轴时 calloc(0) 可能返回 NULL，被会话当成参数错误；至少分配 1 个元素。 */
    plan_axes = calloc(axis_capacity > 0U ? axis_capacity : 1U, sizeof(*plan_axes));
    plan_sensors = calloc(sensor_capacity > 0U ? sensor_capacity : 1U, sizeof(*plan_sensors));
    results = calloc(axis_capacity > 0U ? axis_capacity : 1U, sizeof(*results));
    if (plan_axes == NULL || plan_sensors == NULL || results == NULL) {
        free(plan_axes);
        free(plan_sensors);
        free(results);
        fputs(emaster_text(EMASTER_TEXT_PROBE_OUT_OF_MEMORY), stderr);
        return 1;
    }
    plan_status = emaster_session_plan_build(deployment, plan_axes, axis_capacity,
                                               plan_sensors, sensor_capacity, &plan);
    if (plan_status != EMASTER_SESSION_PLAN_READY) {
        emaster_session_plan_report_failure(
            plan_status, &plan, emaster_text(EMASTER_TEXT_CONTROL_SESSION_PLAN_FAILED));
        free(plan_axes);
        free(plan_sensors);
        free(results);
        return 1;
    }
    fprintf(stdout, emaster_text(EMASTER_TEXT_CONTROL_SESSION_START), deployment->hostname,
            deployment->ethercat_interface, deployment->topology->topology_id,
            (unsigned int)plan.axis_count);
    {
        /*
         * 配置指纹在这里就印出来：它由四个配置文件的内容确定，与本次会话是否跑到
         * OP 无关。报告里记同一个值，现场拿报告对终端就能确认"这份报告是哪份配置
         * 跑出来的"。
         */
        uint64_t config_fingerprint;

        if (emaster_runtime_config_fingerprint(&config_fingerprint)) {
            fprintf(stdout, emaster_text(EMASTER_TEXT_CONTROL_SESSION_CONFIG_FINGERPRINT),
                    (unsigned long long)config_fingerprint);
        }
    }
    (void)fflush(stdout);

    /* 设置轴数量供命令处理使用 */
    external_target_buffer.axis_count = plan.axis_count;
    for (size_t quantity_index = 0U;
         quantity_index < plan.axis_count && quantity_index < EMASTER_EXTERNAL_TARGET_MAX_AXES;
         ++quantity_index)
    {
        axis_quantities[quantity_index] =
            plan.axes[quantity_index].operation_mode != NULL
                ? plan.axes[quantity_index].operation_mode->quantity
                : EMASTER_MODE_QUANTITY_NONE;
    }

    /*
     * 这个部署有没有外部目标可给。模式 6（回零）没有周期目标：参考点搜寻由驱动器
     * 自己走，主站只负责把它带进那个模式并核对结果。
     *
     * 判据是"计划里每根轴的模式"，不是部署里的字符串——计划已经解析过设备事实与
     * 运行方案的匹配。只要有一根轴没有目标，整条外部目标通道就不建（设点口也不建），
     * 否则设点口会照常收记录、计数照常涨，而那一根轴的目标无处可去。
     */
    plan_has_cyclic_targets = emaster_session_plan_has_cyclic_targets(&plan);
    /*
     * 没有轴时不是"回零"：那是纯传感器会话。此前同一个判据把两者混在一起，
     * 于是只接 IMU 时终端打出"按回零（模式 6）运行"，而根本没有驱动器。
     */
    if (plan.axis_count == 0U) {
        fprintf(stdout, "纯传感器会话：%zu 台传感器，无轴，周期 %u ns\n",
                plan.sensor_count, (unsigned)plan.cycle_ns);
        (void)fflush(stdout);
    } else if (!plan_has_cyclic_targets) {
        fputs(emaster_text(EMASTER_TEXT_CONTROL_SESSION_NO_TARGET_CHANNEL), stderr);
    }

    /*
     * C2：按实际构好的计划判定断供先写什么（不是按部署里的字符串，计划已经解析过
     * 设备事实与运行方案的匹配）——判据是运行方案为这个模式声明的量：位置保持，
     * 速度与力矩写 0。不按模式号认：同一个号在不同厂商的说明书里指的不是同一件事。
     */
    external_target_zero_on_loss = plan_has_cyclic_targets &&
                                   plan.axis_count > 0U &&
                                   plan.axes[0].operation_mode != NULL &&
                                   plan.axes[0].operation_mode->quantity !=
                                       EMASTER_MODE_QUANTITY_POSITION;
    if (external_target_zero_on_loss) {
        const char *mode_id = plan.axes[0].operation_mode->mode_id;
        fprintf(stderr, "[MODE] Non-position mode (%s): target source writes zero when "
                        "idle or timed out\n",
                mode_id != NULL ? mode_id : "non-position mode");
    }

    /*
     * 命令服务器由会话自己创建（control_session.c），这里不再另建一个。
     * 此前两处都按同一个格式串建服务器、绑同一个路径，后建的那个会 unlink 掉
     * 前者的套接字文件：多出来的监听线程带着一个已经没人能连上的 fd 一直跑，
     * 会话结束后它的 destroy 还会再把路径 unlink 一次。主站侧路径的构造点
     * 现在只有一处（command_socket_path.h），CLI 工具用的是同一个函数。
     */

    /* 外部目标失活超时由部署配置给出；0 表示未配置，保持内置默认值。 */
    if (deployment->external_target_timeout_ms != 0U) {
        external_target_timeout_ns =
            (uint64_t)deployment->external_target_timeout_ms * UINT64_C(1000000);
    }

    /* P1.1/P1.2: 在进入 OP 之前锁定内存并切换到实时调度策略。 */
    if (!install_rt_primitives(deployment)) {
        fputs("错误：RT 初始化失败，拒绝进入 OP\n", stderr);
        free(plan_axes);
        free(plan_sensors);
        free(results);
        return 1;
    }

    /*
     * P6.3 的那一段在这里算过两个数：跟随误差窗与单步限幅。两者都已删除，
     * 所以这里不再需要从首轴的硬件参数折算系数。
     *
     * 删掉的直接理由：单步限幅比的是相邻两条目标的差，于是同一个配置在 200 Hz
     * 与 1 kHz 下允许的速度差四倍——那是客户端该定的数；跟随误差窗在这条路径上
     * 从来没被赋过值，是一道永远不跳的闸。
     *
     * 保留下来的那一条判据（目标离实际位置太远就拒收）不在这里算系数：它按**每轴**
     * 自己的运行时 608F/6091 读回值折算，在 session_setup.c 里逐轴做。用一个首轴
     * 系数套给所有轴会得到假逐轴——台架第 8、12 席是 25:1，其余 28:1。
     */

    /*
     * 设点通道必须在 install_rt_primitives() **之后**建：它的监听线程要从本线程继承
     * 调度策略与绑核，然后自己退掉实时调度（理由见 server.c 与 thread_sched.h）。
     * 提前建等于让它在未配置的调度策略下出生。
     *
     * 建不起来不拦会话：这条通道是外部输入，没有它主站照样跑（文本动词仍是入口）。
     */
    if (setpoint_channel_enabled() && plan_has_cyclic_targets) {
        char setpoint_path[EMASTER_SOCKET_PATH_CAPACITY];
        int8_t expected_modes[EMASTER_EXTERNAL_TARGET_MAX_AXES];
        size_t mode_index;

        for (mode_index = 0U; mode_index < EMASTER_EXTERNAL_TARGET_MAX_AXES; ++mode_index) {
            expected_modes[mode_index] = EMASTER_SETPOINT_MODE_UNCHECKED;
        }
        /* 数组容量先于 plan.axis_count 收口：轴数超限时下面本来就不建通道，
         * 这里越界写只会把栈弄坏。 */
        for (mode_index = 0U;
             mode_index < plan.axis_count && mode_index < EMASTER_EXTERNAL_TARGET_MAX_AXES;
             ++mode_index) {
            if (plan.axes[mode_index].operation_mode != NULL) {
                expected_modes[mode_index] = plan.axes[mode_index].operation_mode->value;
            }
        }
        if (plan.axis_count <= EMASTER_EXTERNAL_TARGET_MAX_AXES &&
            emaster_setpoint_socket_path(deployment->deployment_id, setpoint_path,
                                         sizeof(setpoint_path))) {
            setpoint_server = emaster_setpoint_server_create(setpoint_path,
                                                             &external_target_buffer,
                                                             plan.axis_count, expected_modes);
        } else {
            fprintf(stderr, "警告：设点通道未开：轴数 %zu 超过上限 %u，或部署 ID 推不出路径\n",
                    plan.axis_count, (unsigned)EMASTER_EXTERNAL_TARGET_MAX_AXES);
        }
    }

    memset(&report, 0, sizeof(report));
    report.config_fingerprint_valid =
        emaster_runtime_config_fingerprint(&report.config_fingerprint);
    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.stop_requested = application_stop_requested;
    /*
     * 绑定外部目标源的唯一前提：部署没有引用固定运动方案。两条路径在周期里二选一，
     * 且外部目标源优先；部署已经写死了轨迹，再挂一个外部源进去，动的是回调，不是
     * 配置——记录下来的"本次按部署跑"就是假话（target_probe 存在的理由就是这条约定）。
     *
     * **这里不许再挂 EMASTER_SETPOINT。** 那个开关管的是设点口（-sp.sock，见下）这
     * 一条**新**通道；而命令口的 set_external_target 在这条口存在之前就是入口，
     * README 的"配置模型"一节也只说这个开关决定建不建设点口。把绑定也压到这个开关
     * 上，等于让一个默认关的新开关悄悄废掉一个已经交付的入口：控制台按 `m` 键起的
     * 主站 + 面板点动、各台架脚本的 set_external_target 会一条不落地被拒
     * （"No external target buffer configured"），而它们各自要看的指标——周期照常
     * 推进、命令流连续、自检退出码 0——**全部照样成立**。2026-10-14 在 MT 上就是这么
     * 拿到一次"通过"的，日志里 6000 条目标一条都没生效。
     *
     * 早年那条"不绑就会跑演示正弦波"的理由已经不成立：回调在没有外部目标时保持
     * 初始位置（见 position_target_source 的末段），不会自己动。
     *
     * 不绑的场合（部署引用了固定运动方案）会话按期"没有运动"处理：不要求设备声明
     * 608F/6091/607D、不建换算表、不写目标。设备只要给得出 PDO，就能进 OP 并被观测。
     */
    if (plan.motion_profile == NULL && plan_has_cyclic_targets) {
        callbacks.position_target_source = position_target_source;
        callbacks.position_target_source_user_data = &external_target_buffer;
        callbacks.external_target_buffer = &external_target_buffer;
    }
    session_status = emaster_soem_control_session(&plan, results, axis_capacity,
                                                  &callbacks, &report);
    /*
     * 失败时把状态码打出来。此前只打一行"总线状态：SAFE-OP=失败…"，读者拿不到
     * 是哪一步失败的；状态码与枚举名一一对应，能直接定位到代码里的返回点。
     */
    if (session_status != EMASTER_CONTROL_SESSION_OK) {
        fprintf(stderr, "会话失败：状态码=%d\n", (int)session_status);
    }

    /*
     * 先停通道再发报告：销毁停掉监听线程之后不会再有记录到达，所以那一份计数就是
     * 整轮的（理由见 setpoint/server.h）。反过来先发报告再停，报告里的数就是个中途
     * 快照，而且窗口多长取决于报告写多久。
     */
    emaster_setpoint_server_destroy(setpoint_server, &setpoint_stats);
    report.setpoint_enabled = setpoint_stats.enabled;
    report.setpoint_records_accepted = setpoint_stats.records_accepted;
    report.setpoint_records_rejected = setpoint_stats.records_rejected;
    report.setpoint_sequence_gaps = setpoint_stats.sequence_gaps;
    report.setpoint_last_sequence = setpoint_stats.last_sequence;
    report.setpoint_last_client_time_ns = setpoint_stats.last_client_time_ns;
    report.setpoint_last_record_age_ns = setpoint_stats.last_record_age_ns;
    report.setpoint_last_reject_reason = setpoint_stats.last_reject_reason;
    report.setpoint_last_reject_axis = setpoint_stats.last_reject_axis;

    /*
     * 报告路径先解成绝对路径再发布。相对路径按进程 CWD 解析，而主站不做 chdir——
     * 只有 bench 脚本先 cd 到仓库根才成立。解不出来时退回配置原值：写到一个不确定
     * 的位置，也好过让整轮已经跑完的运行在最后一步报失败。解析结果同时写进报告，
     * 让"这份文件到底落在哪"成为可核对的事实。
     */
    if (!emaster_run_report_resolve_path(deployment->run_report_path, resolved_report_path,
                                         sizeof(resolved_report_path)))
    {
        (void)snprintf(resolved_report_path, sizeof(resolved_report_path), "%s",
                       deployment->run_report_path);
    }
    (void)snprintf(report.report_path, sizeof(report.report_path), "%s", resolved_report_path);
    /*
     * 把本轮运行记录写进报告。记录器是独立进程，它启动时把文件名写进
     * /tmp/emaster-<部署>-recording.path；主站发布报告时读一次。
     *
     * 这个交汇点存在的理由：报告与会话一一对应，记录文件与会话一一对应，但两个
     * 进程各自命名、互相不知道对方。靠时间戳对是脆的（同一秒可能有两轮、时钟也会
     * 跳），靠标记文件是确定的。读不到标记不算错误——没有记录器时报告照常发布，
     * 只是事后没有逐帧数据。
     */
    {
        char marker_path[256];

        if (emaster_recording_marker_path(deployment->deployment_id, marker_path,
                                          sizeof(marker_path))) {
            FILE *marker = fopen(marker_path, "r");

            if (marker != NULL) {
                if (fgets(report.recording_path, sizeof(report.recording_path), marker) != NULL) {
                    size_t length = strlen(report.recording_path);

                    while (length > 0U &&
                           (report.recording_path[length - 1U] == '\n' ||
                            report.recording_path[length - 1U] == '\r')) {
                        report.recording_path[--length] = '\0';
                    }
                    report.recording_present = report.recording_path[0] != '\0';
                }
                (void)fclose(marker);
            }
        }
    }
    report_published = emaster_run_report_publish(&plan, &report, resolved_report_path,
                                                  deployment->report_archive_keep);
    emaster_master_console_result(&plan, &report, report_published);
    emaster_control_session_report_destroy(&report);
    free(plan_axes);
    free(plan_sensors);
    free(results);
    return session_status == EMASTER_CONTROL_SESSION_OK && report_published ? 0 : 1;
}
