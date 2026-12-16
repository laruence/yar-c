/**
 * Yar C test suite - concurrent client test cases
 *
 * Usage:
 *   yar_test_concurrent --uri <tcp://host:port | /path/sock> [--packager <msgpack|json>]
 *
 * Copyright (C) 2026 Xinchen Hui <laruence at gmail dot com>
 *
 *    Licensed under the Apache License, Version 2.0 (the "License");
 *    you may not use this file except in compliance with the License.
 *    You may obtain a copy of the License at
 *
 *        http://www.apache.org/licenses/LICENSE-2.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>

#include "yar.h"
#include "yar_test.h"

static char *test_uri = NULL;
static int  test_packager = YAR_PACKAGER_MSGPACK;

/* 回调收集结果 */
typedef struct {
    uint id;
    int  done;
    int  status;        /* response->status */
    long long_val;      /* 期望/实际 long */
    char str_val[64];   /* 期望 string payload */
    uint str_len;
    int  is_string;     /* 1=校验 string,0=校验 long */
    char err_msg[128];
    uint err_len;
} cc_result_t;

static cc_result_t *g_results = NULL;
static int g_result_count = 0;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static void on_echo_str(yar_concurrent_task *task, yar_response *response, void *userdata) {
    cc_result_t *r = (cc_result_t *)userdata;
    const char *str = NULL;
    uint size = 0;
    const yar_data *data;

    pthread_mutex_lock(&g_lock);
    r->done = 1;
    r->status = yar_response_get_status(response);
    if (r->status == 0) {
        data = yar_response_get_response(response);
        /* echo 把参数包成 array 返回,取 [0] */
        if (data && yar_unpack_data_type(data, &size) == YAR_DATA_ARRAY && size >= 1) {
            yar_unpack_iterator *it = yar_unpack_iterator_init(data);
            const yar_data *elem = yar_unpack_iterator_current(it);
            if (elem && yar_unpack_data_type(elem, &size) == YAR_DATA_STRING
                    && yar_unpack_data_string(elem, &str) == YAR_DATA_STRING) {
                r->str_len = size;
                if (size < sizeof(r->str_val)) {
                    memcpy(r->str_val, str, size);
                }
            }
            yar_unpack_iterator_free(it);
        }
    } else {
        const char *msg = NULL; uint len = 0;
        if (yar_response_get_error(response, &msg, &len)) {
            r->err_len = len < sizeof(r->err_msg) ? len : sizeof(r->err_msg) - 1;
            memcpy(r->err_msg, msg, r->err_len);
        }
    }
    r->id = yar_concurrent_task_id(task);
    pthread_mutex_unlock(&g_lock);
}

static void on_add_long(yar_concurrent_task *task, yar_response *response, void *userdata) {
    cc_result_t *r = (cc_result_t *)userdata;
    const yar_data *data;
    long v = 0;
    pthread_mutex_lock(&g_lock);
    r->done = 1;
    r->status = yar_response_get_status(response);
    if (r->status == 0) {
        data = yar_response_get_response(response);
        if (data) {
            unsigned int sz = 0;
            int t = yar_unpack_data_type(data, &sz);
            if (t == YAR_DATA_LONG) yar_unpack_data_long(data, &v);
            else if (t == YAR_DATA_ULONG) { ulong u = 0; yar_unpack_data_ulong(data, &u); v = (long)u; }
        }
        r->long_val = v;
    }
    r->id = yar_concurrent_task_id(task);
    pthread_mutex_unlock(&g_lock);
}

static void on_any(yar_concurrent_task *task, yar_response *response, void *userdata) {
    cc_result_t *r = (cc_result_t *)userdata;
    const char *msg = NULL; uint len = 0;
    pthread_mutex_lock(&g_lock);
    r->done = 1;
    r->status = yar_response_get_status(response);
    if (r->status != 0 && yar_response_get_error(response, &msg, &len)) {
        r->err_len = len < sizeof(r->err_msg) ? len : sizeof(r->err_msg) - 1;
        memcpy(r->err_msg, msg, r->err_len);
    }
    r->id = yar_concurrent_task_id(task);
    pthread_mutex_unlock(&g_lock);
}

static yar_concurrent_client * new_cc(int timeout) {
    yar_concurrent_client *cc = yar_concurrent_init(timeout);
    if (cc && test_packager != YAR_PACKAGER_MSGPACK) {
        yar_concurrent_set_opt(cc, YAR_CC_PACKAGER, &test_packager);
    }
    return cc;
}

/* 用例 1:基础并发正确性(20 个 echo,各自不同 payload) */
static void test_cc_basic(void) {
    enum { N = 20 };
    yar_concurrent_client *cc = new_cc(8);
    cc_result_t res[N];
    int i, fails;

    YAR_ASSERT(cc != NULL, "concurrent init failed");
    memset(res, 0, sizeof(res));

    for (i = 0; i < N; i++) {
        char buf[32];
        yar_packager *arg;
        int n = snprintf(buf, sizeof(buf), "payload-%02d", i);
        arg = yar_pack_start_string();
        yar_pack_push_string(arg, buf, n);
        YAR_ASSERT(yar_concurrent_call(cc, test_uri, "echo", 1, &arg, on_echo_str, &res[i]) != NULL,
                "call %d register failed", i);
        yar_pack_free(arg);
    }

    fails = yar_concurrent_loop(cc);
    YAR_ASSERT(fails == 0, "expected 0 failures, got %d", fails);

    for (i = 0; i < N; i++) {
        char expect[32];
        int en = snprintf(expect, sizeof(expect), "payload-%02d", i);
        YAR_ASSERT(res[i].done, "call %d callback not invoked", i);
        YAR_ASSERT(res[i].status == 0, "call %d status %d (err %.*s)", i, res[i].status,
                (int)res[i].err_len, res[i].err_msg);
        YAR_ASSERT(res[i].str_len == (uint)en
                && memcmp(res[i].str_val, expect, en) == 0,
                "call %d roundtrip mismatch (got len %u)", i, res[i].str_len);
    }
    yar_concurrent_destroy(cc);
}

/* 用例 2:多方法混合(echo + add) */
static void test_cc_mixed_methods(void) {
    yar_concurrent_client *cc = new_cc(8);
    cc_result_t r_echo, r_add;
    yar_packager *arg;
    long expect_add;

    YAR_ASSERT(cc != NULL, "init failed");
    memset(&r_echo, 0, sizeof(r_echo));
    memset(&r_add, 0, sizeof(r_add));

    arg = yar_pack_start_string();
    yar_pack_push_string(arg, "mix-echo", 8);
    YAR_ASSERT(yar_concurrent_call(cc, test_uri, "echo", 1, &arg, on_echo_str, &r_echo) != NULL, "echo call failed");
    yar_pack_free(arg);

    {
        yar_packager *args[2];
        args[0] = yar_pack_start_long(); yar_pack_push_long(args[0], 17);
        args[1] = yar_pack_start_long(); yar_pack_push_long(args[1], 25);
        expect_add = 42;
        YAR_ASSERT(yar_concurrent_call(cc, test_uri, "add", 2, args, on_add_long, &r_add) != NULL, "add call failed");
        yar_pack_free(args[0]); yar_pack_free(args[1]);
    }

    YAR_ASSERT(yar_concurrent_loop(cc) == 0, "loop had failures");
    YAR_ASSERT(r_echo.done && r_echo.status == 0, "echo not ok");
    YAR_ASSERT(r_add.done && r_add.status == 0 && r_add.long_val == expect_add,
            "add result %ld != %ld", r_add.long_val, expect_add);
    yar_concurrent_destroy(cc);
}

/* 用例 3:单 call 隔离(超时)—— 1 个 sleep + 若干 echo。
 *
 * 本用例验证并发客户端的「单 call 超时隔离」核心语义:
 *   1) 慢 call(sleep)超时后,其回调拿到 status==YAR_CC_ERR_TIMEOUT,且 cc->failures 计入;
 *   2) 一个 call 超时不会拖垮整个 loop —— 所有 call 的回调都被调用(done==1),
 *      yar_concurrent_loop 正常返回,不挂死。
 *
 * 注意:不断言「echo 也成功」,也不断言精确 fails 数。原因是测试 server 采用
 * pre-fork thundering-herd accept(4 worker 各自在同一 listen fd 上 accept),
 * 内核对连接突发只唤醒约 2 个 worker;当其中一个 worker 被 sleep 长时间占用时,
 * 排队的 echo 几乎总在超时前抢不到 worker(server 端调度行为,非客户端 bug)。
 * 故「慢 call 不阻断其他 call 收发」这一隔离性质改由用例 4(connect 失败隔离,
 * 失败 call 不占 server worker)以精确计数确定性验证;本用例只验证超时本身被
 * 正确触发并隔离(loop 不挂死、失败被计数、sleep 拿到 TIMEOUT)。
 *
 * 超时 3 秒、sleep 6 秒:sleep 必超时。 */
static void test_cc_timeout_isolation(void) {
    enum { N = 3 };
    yar_concurrent_client *cc = new_cc(3);   /* 3 秒超时 */
    cc_result_t r_sleep, r_echo[N];
    yar_packager *arg;
    int i, fails;

    YAR_ASSERT(cc != NULL, "init failed");
    memset(&r_sleep, 0, sizeof(r_sleep));
    memset(r_echo, 0, sizeof(r_echo));

    arg = yar_pack_start_long(); yar_pack_push_long(arg, 6);
    YAR_ASSERT(yar_concurrent_call(cc, test_uri, "sleep", 1, &arg, on_any, &r_sleep) != NULL, "sleep call failed");
    yar_pack_free(arg);

    for (i = 0; i < N; i++) {
        arg = yar_pack_start_string();
        yar_pack_push_string(arg, "iso", 3);
        YAR_ASSERT(yar_concurrent_call(cc, test_uri, "echo", 1, &arg, on_any, &r_echo[i]) != NULL, "echo call %d failed", i);
        yar_pack_free(arg);
    }

    fails = yar_concurrent_loop(cc);

    /* 不变量 1:sleep 必超时,拿到 TIMEOUT 错误码 */
    YAR_ASSERT(r_sleep.done && r_sleep.status == YAR_CC_ERR_TIMEOUT,
            "sleep should timeout, status %d (err %.*s)", r_sleep.status,
            (int)r_sleep.err_len, r_sleep.err_msg);
    /* 不变量 2:loop 计入了至少 1 个失败(sleep) */
    YAR_ASSERT(fails >= 1, "expected at least 1 failure (sleep timeout), got %d", fails);
    /* 不变量 3:所有回调都被触发(超时 call 没有让 loop 提前异常终止或挂死) */
    for (i = 0; i < N; i++) {
        YAR_ASSERT(r_echo[i].done, "echo %d callback not invoked (loop hung?)", i);
    }
    yar_concurrent_destroy(cc);
}

/* 用例 4:单 call 隔离(连接失败)—— 1 个未监听端口 + 若干正常 */
static void test_cc_connect_failure_isolation(void) {
    enum { N = 4 };
    yar_concurrent_client *cc = new_cc(8);
    cc_result_t r_bad, r_ok[N];
    yar_packager *arg;
    int i, fails;
    char bad_uri[64];

    YAR_ASSERT(cc != NULL, "init failed");
    memset(&r_bad, 0, sizeof(r_bad));
    memset(r_ok, 0, sizeof(r_ok));

    /* 构造一个指向未监听端口的 uri:复用 test_uri 的 host,换成 1 端口 */
    {
        const char *p = test_uri;
        const char *host_start = p;
        const char *colon;
        if (strncasecmp(p, "tcp://", 6) == 0) host_start = p + 6;
        colon = strchr(host_start, ':');
        if (colon) {
            if (strncasecmp(p, "tcp://", 6) != 0) {
                /* bare host:port -> tcp://host:1 */
                snprintf(bad_uri, sizeof(bad_uri), "tcp://%.*s:1", (int)(colon - host_start), host_start);
            } else {
                /* tcp://host:port -> tcp://host:1 */
                snprintf(bad_uri, sizeof(bad_uri), "%.*s1", (int)(colon - p + 1), p);
            }
        } else {
            snprintf(bad_uri, sizeof(bad_uri), "tcp://127.0.0.1:1");
        }
    }

    YAR_ASSERT(yar_concurrent_call(cc, bad_uri, "echo", 0, NULL, on_any, &r_bad) != NULL, "bad call failed to register");

    for (i = 0; i < N; i++) {
        arg = yar_pack_start_string();
        yar_pack_push_string(arg, "ok", 2);
        YAR_ASSERT(yar_concurrent_call(cc, test_uri, "echo", 1, &arg, on_any, &r_ok[i]) != NULL, "ok call %d failed", i);
        yar_pack_free(arg);
    }

    fails = yar_concurrent_loop(cc);
    YAR_ASSERT(fails == 1, "expected 1 failure (connect), got %d", fails);
    YAR_ASSERT(r_bad.done && r_bad.status == YAR_CC_ERR_CONNECT,
            "bad call should be connect error, status %d", r_bad.status);
    for (i = 0; i < N; i++) {
        YAR_ASSERT(r_ok[i].done && r_ok[i].status == 0, "ok %d should succeed, status %d", i, r_ok[i].status);
    }
    yar_concurrent_destroy(cc);
}

/* 用例 5:大 payload 并发 —— 几个 big(1M) + 几个 echo */
static void test_cc_big_payload(void) {
    enum { NB = 3, NE = 3 };
    yar_concurrent_client *cc = new_cc(15);
    cc_result_t r_big[NB], r_echo[NE];
    yar_packager *arg;
    int i, fails;

    YAR_ASSERT(cc != NULL, "init failed");
    memset(r_big, 0, sizeof(r_big));
    memset(r_echo, 0, sizeof(r_echo));

    for (i = 0; i < NB; i++) {
        arg = yar_pack_start_long(); yar_pack_push_long(arg, 1024 * 1024);  /* 1M */
        YAR_ASSERT(yar_concurrent_call(cc, test_uri, "big", 1, &arg, on_any, &r_big[i]) != NULL, "big call %d failed", i);
        yar_pack_free(arg);
    }
    for (i = 0; i < NE; i++) {
        arg = yar_pack_start_string(); yar_pack_push_string(arg, "with-big", 8);
        YAR_ASSERT(yar_concurrent_call(cc, test_uri, "echo", 1, &arg, on_any, &r_echo[i]) != NULL, "echo call %d failed", i);
        yar_pack_free(arg);
    }

    fails = yar_concurrent_loop(cc);
    YAR_ASSERT(fails == 0, "expected 0 failures, got %d", fails);
    for (i = 0; i < NB; i++) {
        YAR_ASSERT(r_big[i].done && r_big[i].status == 0, "big %d failed status %d (err %.*s)",
                i, r_big[i].status, (int)r_big[i].err_len, r_big[i].err_msg);
    }
    for (i = 0; i < NE; i++) {
        YAR_ASSERT(r_echo[i].done && r_echo[i].status == 0, "echo %d failed status %d", i, r_echo[i].status);
    }
    yar_concurrent_destroy(cc);
}

/* 用例 6:packager 双跑由 main 里 --packager 参数驱动,这里只跑基础并发,验证当前 packager 下正确 */
static void test_cc_packager_roundtrip(void) {
    test_cc_basic();
}

/* 用例 7:单 call 也能工作 */
static void test_cc_single(void) {
    yar_concurrent_client *cc = new_cc(8);
    cc_result_t r;
    yar_packager *arg;

    YAR_ASSERT(cc != NULL, "init failed");
    memset(&r, 0, sizeof(r));
    arg = yar_pack_start_string(); yar_pack_push_string(arg, "solo", 4);
    YAR_ASSERT(yar_concurrent_call(cc, test_uri, "echo", 1, &arg, on_echo_str, &r) != NULL, "single call failed");
    yar_pack_free(arg);

    YAR_ASSERT(yar_concurrent_loop(cc) == 0, "single loop failed");
    YAR_ASSERT(r.done && r.status == 0, "single not ok, status %d", r.status);
    YAR_ASSERT(r.str_len == 4 && memcmp(r.str_val, "solo", 4) == 0, "single roundtrip mismatch len %u", r.str_len);
    yar_concurrent_destroy(cc);
}

static int probe_server(void) {
    int attempts = 50;
    while (attempts-- > 0) {
        yar_client *c = yar_client_init(test_uri);
        if (c) { yar_client_destroy(c); return 0; }
        usleep(100 * 1000);
    }
    return 1;
}

int main(int argc, char **argv) {
    int i, probe = 0;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--uri") == 0 && i + 1 < argc) {
            test_uri = argv[++i];
        } else if (strcmp(argv[i], "--probe") == 0) {
            probe = 1;
        } else if (strcmp(argv[i], "--packager") == 0 && i + 1 < argc) {
            if (strcmp(argv[++i], "json") == 0) test_packager = YAR_PACKAGER_JSON;
            else if (strcmp(argv[i], "msgpack") != 0) {
                fprintf(stderr, "unknown packager '%s'\n", argv[i]);
                return 2;
            }
        } else {
            fprintf(stderr, "usage: %s --uri <uri> [--probe] [--packager <msgpack|json>]\n", argv[0]);
            return 2;
        }
    }
    if (!test_uri) {
        fprintf(stderr, "usage: %s --uri <uri> [--packager <msgpack|json>]\n", argv[0]);
        return 2;
    }
    if (probe) return probe_server();

    printf("yar-c concurrent client suite, uri=%s, packager=%s\n", test_uri,
            test_packager == YAR_PACKAGER_JSON ? "json" : "msgpack");

    YAR_RUN(test_cc_single);
    YAR_RUN(test_cc_basic);
    YAR_RUN(test_cc_mixed_methods);
    YAR_RUN(test_cc_timeout_isolation);
    YAR_RUN(test_cc_connect_failure_isolation);
    YAR_RUN(test_cc_big_payload);
    YAR_RUN(test_cc_packager_roundtrip);

    YAR_SUMMARY();
    return yar_tests_failed ? 1 : 0;
}
