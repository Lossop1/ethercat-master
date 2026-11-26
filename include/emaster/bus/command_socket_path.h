#ifndef EMASTER_BUS_COMMAND_SOCKET_PATH_H
#define EMASTER_BUS_COMMAND_SOCKET_PATH_H

/*
 * 命令套接字路径的唯一构造点，以及 CLI 工具共用的选项解析。
 *
 * 存在原因：主站按部署 ID 建套接字（/tmp/emaster-<deployment_id>.sock），而各 CLI
 * 工具此前各自写死一份路径字面量——emaster-move/move-deg/watch 三处写死台架双轴，
 * status_client 更是拼成了 /tmp/emaster-orangemaster.sock，永远匹配不上任何部署。
 * 换个部署或改个命名，工具要么连错主站，要么连不上却看不出原因。
 *
 * 因此格式串只写在这里一份，工具和主站都从这里取路径。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "emaster/cli/option_match.h"

/* 套接字路径上限。sun_path 是 108 字节，但 sockaddr_un 的容量检查留给调用方，
 * 这里只要求放得下路径字符串本身。 */
#define EMASTER_SOCKET_PATH_CAPACITY 256U

/*
 * 由部署 ID 构造"当前记录文件"标记路径。
 *
 * 运行记录器是独立进程，它启动时把正在写的文件名写进这个标记；主站发布报告时读一次，
 * 把文件名写进报告。这样"这份报告对应哪份记录"不需要靠时间戳猜——两个进程各自写的
 * 东西，只有这一个交汇点。
 *
 * 用 /tmp 的理由与套接字一致：它描述的是"此刻这台机器上正在发生什么"，不是持久配置。
 */
static inline bool emaster_recording_marker_path(const char *deployment_id,
                                                 char *buffer,
                                                 size_t capacity)
{
    int written;

    if (buffer == NULL || capacity == 0U)
    {
        return false;
    }
    buffer[0] = '\0';
    if (deployment_id == NULL || deployment_id[0] == '\0')
    {
        return false;
    }
    written = snprintf(buffer, capacity, "/tmp/emaster-%s-recording.path", deployment_id);
    return written > 0 && (size_t)written < capacity;
}

/* 未显式指定部署时读这个环境变量。台架脚本已经在用部署 ID 做变量名，
 * 环境变量是同一件事在命令行上的延续。 */
#define EMASTER_DEPLOYMENT_ENV "EMASTER_DEPLOYMENT"

/*
 * 由部署 ID 构造命令套接字路径。成功返回 true。
 * 部署 ID 为空或结果放不下时返回 false，并把 buffer 置为空串——宁可让调用方
 * 报错，也不要留下一个半截路径去连别的部署。
 */
static inline bool emaster_command_socket_path(const char *deployment_id,
                                               char *buffer,
                                               size_t capacity)
{
    int written;

    if (buffer == NULL || capacity == 0U)
    {
        return false;
    }
    buffer[0] = '\0';
    if (deployment_id == NULL || deployment_id[0] == '\0')
    {
        return false;
    }
    written = snprintf(buffer, capacity, "/tmp/emaster-%s.sock", deployment_id);
    return written > 0 && (size_t)written < capacity;
}

/*
 * 由部署 ID 构造**观测**套接字路径（命令套接字的姊妹通道）。
 *
 * 两个套接字必须由同一个部署 ID 推导、且格式串各自只写一份：命令通道可写、
 * 影响控制；观测通道只读、纯旁路。把它们拼在同一个路径上会让"连错主站"从
 * 一个可诊断的错误变成一次静默的误控制。因此命令用 /tmp/emaster-<id>.sock，
 * 观测用 /tmp/emaster-<id>-obs.sock，后者不可能与前者碰撞（部署 ID 不含
 * "-obs" 后缀是配置校验保证的约定）。
 */
static inline bool emaster_observation_socket_path(const char *deployment_id,
                                                   char *buffer,
                                                   size_t capacity)
{
    int written;

    if (buffer == NULL || capacity == 0U)
    {
        return false;
    }
    buffer[0] = '\0';
    if (deployment_id == NULL || deployment_id[0] == '\0')
    {
        return false;
    }
    written = snprintf(buffer, capacity, "/tmp/emaster-%s-obs.sock", deployment_id);
    return written > 0 && (size_t)written < capacity;
}

/*
 * 由部署 ID 构造**设点**套接字路径（第三个通道）。
 *
 * 与前两个通道同一理由：命令口可写、影响控制且是文本；观测口只读、二进制；设点口
 * 只写、二进制、是周期路径唯一的输入。三条路径由同一个部署 ID 推导、格式串各自只写
 * 一份，拼错一个字就是把设点发到别的部署上去。用 -sp 后缀，与 -obs 一样不可能与
 * 命令口碰撞。
 */
static inline bool emaster_setpoint_socket_path(const char *deployment_id,
                                                char *buffer,
                                                size_t capacity)
{
    int written;

    if (buffer == NULL || capacity == 0U)
    {
        return false;
    }
    buffer[0] = '\0';
    if (deployment_id == NULL || deployment_id[0] == '\0')
    {
        return false;
    }
    written = snprintf(buffer, capacity, "/tmp/emaster-%s-sp.sock", deployment_id);
    return written > 0 && (size_t)written < capacity;
}

/*
 * CLI 共用选项解析：把 --socket <路径> / --deployment <ID> 从 argv 里摘掉，
 * 其余参数原地左移，使调用方原有的位置参数解析完全不用改（返回新的 argc）。
 *
 * 路径优先级：--socket 显式路径 > --deployment 显式部署 > 环境变量 EMASTER_DEPLOYMENT。
 * 三者都没有时返回 false——**不去猜**。此前写死一个默认值正是这些工具静默连错
 * 主站的来源，未知时让调用方报错退出比猜一个更安全。
 *
 * 选项缺参数（--socket 后没有值）时同样返回 false，并且不消费它，调用方可以据此报错。
 *
 * 带值的长选项两种写法都认：`--socket <路径>` 与 `--socket=<路径>`。`--` 结束选项，
 * 它本身被吃掉，其后的参数一律当操作数原样留下。
 */
static inline bool emaster_cli_resolve_socket(int *argc,
                                              char **argv,
                                              char *buffer,
                                              size_t capacity)
{
    static const char socket_option[] = "--socket";
    static const char deployment_option[] = "--deployment";
    const char *explicit_socket = NULL;
    const char *deployment = NULL;
    int write_index = 1;
    bool options_ended = false;

    if (buffer == NULL || capacity == 0U)
    {
        return false;
    }
    buffer[0] = '\0';
    if (argc == NULL || argv == NULL)
    {
        return false;
    }

    for (int read_index = 1; read_index < *argc; ++read_index)
    {
        const char *argument = argv[read_index];
        const char *next = (read_index + 1 < *argc) ? argv[read_index + 1] : NULL;
        const char *value = NULL;
        bool consumed_next = false;
        emaster_cli_option_result_t result;

        if (options_ended || strcmp(argument, "--") == 0)
        {
            /* `--` 之后全是操作数。`--` 自身不留下。 */
            if (!options_ended)
            {
                options_ended = true;
                continue;
            }
            argv[write_index++] = argv[read_index];
            continue;
        }

        result = emaster_cli_option_match(argument, socket_option, next, &value, &consumed_next);
        if (result == EMASTER_CLI_OPTION_VALUE)
        {
            explicit_socket = value;
        }
        else if (result == EMASTER_CLI_OPTION_MISSING)
        {
            /* 缺参数或下一个就是另一个选项：不消费，交由调用方报错。 */
            return false;
        }
        else
        {
            result = emaster_cli_option_match(argument, deployment_option, next, &value, &consumed_next);
            if (result == EMASTER_CLI_OPTION_VALUE)
            {
                deployment = value;
            }
            else if (result == EMASTER_CLI_OPTION_MISSING)
            {
                return false;
            }
        }

        if (result != EMASTER_CLI_OPTION_NONE)
        {
            if (consumed_next)
            {
                ++read_index;
            }
            continue;
        }

        argv[write_index++] = argv[read_index];
    }
    *argc = write_index;

    if (explicit_socket != NULL)
    {
        size_t length = strlen(explicit_socket);

        if (length + 1U > capacity)
        {
            return false;
        }
        memcpy(buffer, explicit_socket, length + 1U);
        return true;
    }
    if (deployment == NULL)
    {
        deployment = getenv(EMASTER_DEPLOYMENT_ENV);
    }
    return emaster_command_socket_path(deployment, buffer, capacity);
}

#endif /* EMASTER_BUS_COMMAND_SOCKET_PATH_H */
