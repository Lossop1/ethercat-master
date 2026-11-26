#include "emaster/config/runtime_config_load.h"

#include "emaster/config/config_reader.h"
#include "emaster/config/generated_apply.h"
#include "emaster/config/generated_catalog.h"
#include "emaster/config/generated_deployment.h"
#include "emaster/config/generated_runtime.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/*
 * 四个读取器常驻，直到进程结束都不关：
 * 填进结构体的字符串指向读取器那块缓冲，关掉就等于把配置里的每个字符串
 * 变成悬垂指针。第一版在每族加载后 close，运行结果是"引用了不存在的 ID"——
 * 而真正的原因不是查找失败，是内存已经没了。
 */
static emaster_config_reader_t g_readers[4];
static bool g_loaded = false;

/*
 * 四个文件的内容指纹。加载顺序固定，文件名与内容一起进哈希：只把内容从一个文件
 * 挪到另一个文件，指纹也会变。在 apply 之前计算 —— apply 会就地插 NUL、去转义，
 * 之后再哈希算的就不是磁盘上的字节了。
 */
#define EMASTER_CONFIG_FNV_OFFSET UINT64_C(14695981039346656037)
#define EMASTER_CONFIG_FNV_PRIME UINT64_C(1099511628211)

static uint64_t g_config_fingerprint = 0U;

static uint64_t fnv1a_bytes(uint64_t hash, const void *data, size_t size)
{
    const unsigned char *bytes = (const unsigned char *)data;
    size_t index;

    for (index = 0U; index < size; ++index)
    {
        hash ^= (uint64_t)bytes[index];
        hash *= EMASTER_CONFIG_FNV_PRIME;
    }
    return hash;
}

/*
 * 配置版本。没有这一条时，一份旧配置在加载失败时只会报"缺键"——用户分不清是
 * 配置版本不对还是配置写错了，而这两件事的处置完全不同：前者重新生成，后者改配置。
 *
 * 只校验 runtime.flat：它是"运行方案 + 运动方案"的载体，字段演进最快；另外三个
 * 文件的结构变更同样要升版本，但把版本号集中在一处，读取路径只多一次取值。
 */
#define EMASTER_CONFIG_SCHEMA_VERSION 1U

static bool check_schema_version(size_t slot, const char *name)
{
    uint32_t version = 0U;

    if (!emaster_config_reader_u32(&g_readers[slot], "schema_version", &version)) {
        fprintf(stderr,
                "配置版本缺失：%s 里没有 schema_version。这是一份旧版配置，"
                "请用当前版本的 tools/gen/emaster_config.py build 重新生成。\n",
                name);
        return false;
    }
    if (version != EMASTER_CONFIG_SCHEMA_VERSION) {
        fprintf(stderr,
                "配置版本不符：%s 的 schema_version=%u，主站要求 %u。"
                "请用当前版本的生成器重新生成配置。\n",
                name, (unsigned)version, (unsigned)EMASTER_CONFIG_SCHEMA_VERSION);
        return false;
    }
    return true;
}

static bool load_one(size_t slot, const char *directory, const char *name,
                     bool (*apply)(const emaster_config_reader_t *), bool require_schema)
{    char path[512];
    int written;

    written = snprintf(path, sizeof(path), "%s/%s", directory, name);
    if (written < 0 || (size_t)written >= sizeof(path))
    {
        fprintf(stderr, "配置路径过长：%s/%s\n", directory, name);
        return false;
    }
    if (!emaster_config_reader_open(&g_readers[slot], path))
    {
        fprintf(stderr, "打不开 %s\n", path);
        return false;
    }
    /* 先哈希磁盘上的原始字节，再让 apply 就地改写缓冲。 */
    g_config_fingerprint = fnv1a_bytes(g_config_fingerprint, name, strlen(name) + 1U);
    g_config_fingerprint =
        fnv1a_bytes(g_config_fingerprint, g_readers[slot].buffer, g_readers[slot].size);
    if (require_schema && !check_schema_version(slot, name)) { return false; }
    if (!apply(&g_readers[slot]))
    {
        /*
         * 指名道姓地说出是哪个键。原来这里只有一句"缺键、类型不符，或引用了不存在的
         * ID"—— 三种完全不同的原因混成一句，实测四条故意造坏的配置里三条报的是同一
         * 句话。改配置的人需要知道的正是哪一个键。
         *
         * "引用了不存在的 ID" 这一类不走读取器（ID 是取到了、但在已加载的数组里查不到），
         * 所以这里单独说清楚：取到的键都在，失败在跨族引用上。
         */
        const char *why = NULL;
        const char *key = emaster_config_reader_last_failure(&why);

        if (key != NULL)
        {
            fprintf(stderr, "解析失败 %s：配置项 '%s' —— %s\n", path, key,
                    why != NULL ? why : "未知原因");
        }
        else
        {
            /*
             * 走到这里说明失败发生在**生成代码自己的检查**里（范围检查、
             * 跨族 ID 查找），那些地方还没有记录原因。
             * 所以这里只能如实列举可能性，不能挑一个说得像结论 ——
             * 第一版在这里断言"跨族引用查不到"，而实测一条值超范围的配置
             * 被报成了那个，是自信的错误结论。
             */
            fprintf(stderr, "解析失败 %s：失败原因未被记录（生成代码里有漏登记的检查）\n",
                    path);
        }
        return false;
    }
    return true;
}

bool emaster_runtime_config_load(const char *directory)
{
    if (directory == NULL || directory[0] == '\0')
    {
        return false;
    }
    if (g_loaded)
    {
        return true;
    }
    g_config_fingerprint = EMASTER_CONFIG_FNV_OFFSET;
    /* 顺序不能颠倒：部署按 ID 引用前三者。 */
    if (!load_one(0U, directory, "topologies.flat", emaster_generated_config_apply, false) ||
        !load_one(1U, directory, "catalog.flat", emaster_generated_catalog_apply, false) ||
        !load_one(2U, directory, "runtime.flat", emaster_generated_runtime_apply, true) ||
        !load_one(3U, directory, "deployments.flat", emaster_generated_deployment_apply, false))
    {
        return false;
    }
    g_loaded = true;
    return true;
}

bool emaster_runtime_config_fingerprint(uint64_t *fingerprint)
{
    if (fingerprint == NULL || !g_loaded)
    {
        return false;
    }
    *fingerprint = g_config_fingerprint;
    return true;
}
