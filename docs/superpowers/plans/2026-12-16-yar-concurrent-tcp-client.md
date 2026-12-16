# Yar C 并发 TCP 客户端 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 在 `libyar` 中新增一个基于 libevent 的真正并发 TCP 客户端,一个 event loop 同时驱动 N 个非阻塞连接并行收发,一请求一连接以支持 4 层 VIP 后端请求打散。

**Architecture:** 新增独立模块 `yar_concurrent.c`/`yar_concurrent.h`,与现有同步 `yar_client` 并存、不改动同步客户端。单线程 libevent(legacy 1.x global-base API,与 `yar_server.c` 一致)event loop;PHP 风格 `call` 注册 + `loop` 驱动 + 回调交付;状态机 `CONNECTING→SENDING→READ_HEADER→READ_BODY→DONE`;单 call 隔离的错误与超时。

**Tech Stack:** C99, autotools, libevent (legacy `event.h` API: `event_init`/`event_set`/`event_add`/`event_del`/`event_dispatch`/`event_loopexit`/`evtimer_set`), msgpack-c / cJSON(通过现有 `yar_pack`/`yar_response` 间接使用)。

**关键 API 约定(本计划内所有代码遵守):**
- libevent 用 **legacy global-base** 风格(server.c 已如此):`event_init()` 初始化全局 base,`event_set`+`event_add` 注册,`event_dispatch` 跑 loop,`event_loopexit(NULL)` 让 loop 在当前回调返回后退出。
- 事件结构体内嵌在 task 里(`struct event ev; struct event timer_ev;`),用 `event_set` 重设、`event_add`/`event_del` 切换。
- timer 用 `evtimer_set(&task->timer_ev, cb, task)` + `event_add(&task->timer_ev, &tv)`(fd=-1 的定时事件)。
- 错误码沿用 PHP-yar 习惯:`YAR_ERR_*` 不在 C 库导出,本客户端用通用非零码:`YAR_CC_ERR_CONNECT=1`(连接失败)、`YAR_CC_ERR_TIMEOUT=2`(超时)、`YAR_CC_ERR_NETWORK=3`(收发错/EOF)、`YAR_CC_ERR_PROTOCOL=4`(magic/长度/packager 校验失败)。

**参考实现:** 内网 kwdt `src/test/kwdt_bench.c` 的 epoll async 状态机(已对齐,见设计文档)。

---

## File Structure

- **Create:** `yar_concurrent.h` — 公共 API(结构体前向声明 + 函数原型 + 回调类型 + opt 枚举)。
- **Create:** `yar_concurrent.c` — 全部实现(状态机、事件回调、打包/解包、生命周期)。
- **Modify:** `Makefile.am` — `libyar_la_SOURCES` 加 `yar_concurrent.c`,`include_HEADERS` 加 `yar_concurrent.h`。
- **Modify:** `tests/Makefile` — 加 `yar_test_concurrent` 二进制构建规则。
- **Create:** `tests/test_concurrent_client.c` — 并发客户端测试套件(7 个用例)。
- **Modify:** `tests/run_all.sh` — 在 pre-fork daemon 阶段顺带跑并发客户端测试。
- **No change:** `yar_client.c`/`yar_server.c` 等现有文件。

---

## Task 1: 公共头文件 `yar_concurrent.h`

**Files:**
- Create: `yar_concurrent.h`

- [ ] **Step 1: 写头文件**

```c
/**
 * Yar - Concurrent RPC Server for PHP, C etc
 *
 * Copyright (C) 2012-2012 Xinchen Hui <laruence at gmail dot com>
 *
 *    Licensed under the Apache License, Version 2.0 (the "License");
 *    you may not use this file except in compliance with the License.
 *    You may obtain a copy of the License at
 *
 *        http://www.apache.org/licenses/LICENSE-2.0
 *
 *    Unless required by applicable law or agreed to in writing, software
 *    distributed under the License is distributed on an "AS IS" BASIS,
 *    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *    See the License for the specific language governing permissions and
 *    limitations under the License.
 */

#ifndef YAR_CONCURRENT_H
#define YAR_CONCURRENT_H

#include "yar_common.h"
#include "yar_response.h"
#include "yar_pack.h"

/* 客户端产生的错误码(填入 response->status) */
#define YAR_CC_ERR_CONNECT   1   /* 连接失败 */
#define YAR_CC_ERR_TIMEOUT   2   /* 单 call 超时 */
#define YAR_CC_ERR_NETWORK   3    /* 收发错 / 对端关闭 */
#define YAR_CC_ERR_PROTOCOL  4    /* magic / body_len / packager 校验失败 */

typedef struct _yar_concurrent_task    yar_concurrent_task;
typedef struct _yar_concurrent_client  yar_concurrent_client;

typedef enum {
    YAR_CC_PACKAGER = 1   /* val 指向 int,取 YAR_PACKAGER_MSGPACK / YAR_PACKAGER_JSON */
} yar_concurrent_opt;

/* 成功与失败都回调;失败时 response->status 为上述 YAR_CC_ERR_* 且带 error。
 * 注意:回调内禁止调用 yar_concurrent_call / yar_concurrent_loop(不在事件
 * 回调中修改在途集合);要批量就先注册完所有 call 再 yar_concurrent_loop。 */
typedef void (*yar_concurrent_cb)(yar_concurrent_task *task,
                                  yar_response *response,
                                  void *userdata);

/* 创建并发客户端;timeout 为单 call 超时秒数,0 用内部默认(5 秒)。
 * 返回 NULL 表示 event_init() 失败。 */
yar_concurrent_client * yar_concurrent_init(int timeout);

int  yar_concurrent_set_opt(yar_concurrent_client *cc,
                            yar_concurrent_opt opt, void *val);

/* 注册一个调用:打包请求、发起非阻塞 connect,立即返回 task。
 * uri/method 内部 strdup,注册后调用方即可释放自己的串。
 * 打包或 socket() 失败返回 NULL(不产生回调);一旦 connect 成功发起
 * (EINPROGRESS),后续成败都走 callback。 */
yar_concurrent_task * yar_concurrent_call(yar_concurrent_client *cc,
                                          char *uri, char *method,
                                          uint num_args, yar_packager *args[],
                                          yar_concurrent_cb callback,
                                          void *userdata);

/* 驱动 event loop 直到所有已注册 call 完成。返回失败(0)的 task 数;
 * 全部成功返回 0。 */
int  yar_concurrent_loop(yar_concurrent_client *cc);

uint yar_concurrent_task_id(yar_concurrent_task *task);

/* 释放客户端及其所有 task(含未 loop 完的)。回调里不要自行释放。 */
void yar_concurrent_destroy(yar_concurrent_client *cc);

#endif
/*
 * Local variables:
 * tab-width: 4
 * c-basic-offset: 4
 * End:
 * vim600: noet sw=4 ts=4 fdm=marker
 * vim<600: sw=4 ts=4
 */
```

- [ ] **Step 2: 提交**

```bash
git add yar_concurrent.h
git commit -m "feat(concurrent): 新增并发 TCP 客户端公共头文件"
```

---

## Task 2: 实现骨架 — 结构体、init/destroy/set_opt、call 打包与建连

本任务交付能编译、能 `init`/`call`(发起 connect)/`destroy` 但 loop 尚未驱动的骨架。先让基础设施立起来。

**Files:**
- Create: `yar_concurrent.c`
- Modify: `Makefile.am`

- [ ] **Step 1: 修改 `Makefile.am`**

把 `yar_concurrent.c` 加入源文件、`yar_concurrent.h` 加入头文件。修改后这两行应为:

```make
libyar_la_SOURCES=yar_server.c yar_client.c yar_concurrent.c yar_response.c yar_request.c yar_pack.c yar_msgpack.c yar_protocol.c yar_json.c yar_log.c
```
```make
include_HEADERS=yar.h yar_common.h yar_server.h yar_client.h yar_concurrent.h yar_response.h yar_request.h yar_pack.h yar_msgpack.h yar_protocol.h yar_json.h yar_log.h
```

- [ ] **Step 2: 写 `yar_concurrent.c` 的结构体 + init/destroy/set_opt + 打包/建连**

完整文件内容(本任务先写到 `yar_concurrent_call` 结束,事件回调和 loop 留空壳在 Task 3/4 填):

```c
/**
 * Yar - Concurrent RPC Server for PHP, C etc
 *
 * Copyright (C) 2012-2012 Xinchen Hui <laruence at gmail dot com>
 *
 *    Licensed under the Apache License, Version 2.0 (the "License");
 *    you may not use this file except in compliance with the License.
 *    You may obtain a copy of the License at
 *
 *        http://www.apache.org/licenses/LICENSE-2.0
 *
 *    Unless required by applicable law or agreed to in writing, software
 *    distributed under the License is distributed on an "AS IS" BASIS,
 *    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *    See the License for the specific language governing permissions and
 *    limitations under the License.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#include "event.h"          /* libevent legacy API */

#include "yar_common.h"
#include "yar_log.h"
#include "yar_pack.h"
#include "yar_protocol.h"
#include "yar_request.h"
#include "yar_response.h"
#include "yar_concurrent.h"

#define YAR_CC_DEFAULT_TIMEOUT 5

typedef enum {
    YAR_CC_ST_CONNECTING,
    YAR_CC_ST_SENDING,
    YAR_CC_ST_READ_HEADER,
    YAR_CC_ST_READ_BODY,
    YAR_CC_ST_DONE
} yar_cc_state;

struct _yar_concurrent_task {
    uint                 id;
    int                  fd;
    yar_cc_state         state;
    struct event         ev;
    struct event         timer_ev;
    int                  timer_added;

    char                *uri;
    char                *method;
    yar_payload          out;        /* 已打包请求字节 */
    uint                 out_sent;

    char                 header_buf[sizeof(yar_header)];
    uint                 header_read;
    char                *body;       /* 接收缓冲(header+body) */
    uint                 body_alloc;
    uint                 body_read;
    uint                 body_len;

    yar_concurrent_cb    callback;
    void                *userdata;
    yar_response        *response;
    int                  failed;

    struct _yar_concurrent_client *cc;
    struct _yar_concurrent_task *next;
};

struct _yar_concurrent_client {
    int                  packager;     /* YAR_PACKAGER_MSGPACK | YAR_PACKAGER_JSON */
    int                  timeout;      /* 秒,0=默认 */
    yar_concurrent_task *calls;        /* 在途链表 */
    int                  pending;      /* 未完成计数 */
    uint                 next_id;
    int                  failures;     /* loop 失败累计 */
    int                  base_inited;  /* event_init 是否由本实例触发 */
};

/* ---- forward decls(Task 3/4 实现)---- */
static void yar_cc_on_event(int fd, short events, void *arg);
static void yar_cc_on_timer(int fd, short events, void *arg);

/* ---- helpers ---- */

static void yar_cc_task_free(yar_concurrent_task *task) {
    if (!task) return;
    if (task->fd > 0) {
        close(task->fd);
    }
    /* event_del on never-added events is a no-op in libevent */
    event_del(&task->ev);
    event_del(&task->timer_ev);
    if (task->out.data) {
        free(task->out.data);
    }
    if (task->body) {
        free(task->body);
    }
    if (task->uri) {
        free(task->uri);
    }
    if (task->method) {
        free(task->method);
    }
    if (task->response) {
        yar_response_free(task->response);
        free(task->response);
    }
    free(task);
}

void yar_concurrent_destroy(yar_concurrent_client *cc) {
    yar_concurrent_task *t;
    if (!cc) return;
    t = cc->calls;
    while (t) {
        yar_concurrent_task *next = t->next;
        yar_cc_task_free(t);
        t = next;
    }
    free(cc);
}

yar_concurrent_client * yar_concurrent_init(int timeout) {
    yar_concurrent_client *cc = calloc(1, sizeof(yar_concurrent_client));
    if (!cc) {
        return NULL;
    }
    cc->packager = YAR_PACKAGER_MSGPACK;
    cc->timeout = timeout ? timeout : YAR_CC_DEFAULT_TIMEOUT;
    /* libevent legacy global base: server.c 在 yar_server_run 里 event_init()。
     * 客户端独立使用时若尚未 init,在此初始化全局 base。event_init() 可重复
     * 调用(返回同一个全局 base),故无需判重。 */
    if (!event_init()) {
        free(cc);
        return NULL;
    }
    return cc;
}

int yar_concurrent_set_opt(yar_concurrent_client *cc, yar_concurrent_opt opt, void *val) {
    if (!cc) return 0;
    switch (opt) {
        case YAR_CC_PACKAGER:
            cc->packager = *(int *)val;
            return 1;
        default:
            return 0;
    }
}

uint yar_concurrent_task_id(yar_concurrent_task *task) {
    return task ? task->id : 0;
}

/* 解析 uri 成 sockaddr,返回 fd(已设非阻塞)或 -1。
 * 支持 tcp://host:port、host:port、/path/unix.sock 三种形式(与 yar_client_init 对齐)。 */
static int yar_cc_resolve(const char *uri, struct sockaddr_storage *sa, socklen_t *sa_len, int *family) {
    const char *p = uri;
    char host[1024];

    if (strncasecmp(p, "tcp://", sizeof("tcp://") - 1) == 0) {
        p += sizeof("tcp://") - 1;
    }

    if (p[0] == '/') {
        /* unix socket */
        struct sockaddr_un *usa = (struct sockaddr_un *)sa;
        if (strlen(p) >= sizeof(usa->sun_path)) {
            alog(YAR_ERROR, "unix socket path too long '%s'", p);
            return -1;
        }
        usa->sun_family = AF_UNIX;
        memcpy(usa->sun_path, p, strlen(p) + 1);
        *sa_len = SUN_LEN(usa);
        *family = AF_UNIX;
        return socket(AF_UNIX, SOCK_STREAM, 0);
    } else {
        char *delim;
        int port, addrtype;
        struct hostent *hptr;
        struct sockaddr_in *isa;
        char *addr;
        char **addr_list;

        if (!(delim = strchr(p, ':'))) {
            alog(YAR_ERROR, "port not specified in uri '%s'", uri);
            return -1;
        }
        if ((size_t)(delim - p) >= sizeof(host)) {
            alog(YAR_ERROR, "host name too long in uri '%s'", uri);
            return -1;
        }
        memcpy(host, p, delim - p);
        host[delim - p] = '\0';
        port = atoi(delim + 1);

        if (!(hptr = gethostbyname(host))) {
            alog(YAR_ERROR, "failed to resolve host '%s'", host);
            return -1;
        }
        yar_copy_unaligned(&addrtype, &hptr->h_addrtype, sizeof(addrtype));
        if (addrtype != AF_INET) {
            alog(YAR_ERROR, "only AF_INET supported, got %d", addrtype);
            return -1;
        }
        yar_copy_unaligned(&addr_list, &hptr->h_addr_list, sizeof(addr_list));
        yar_copy_unaligned(&addr, addr_list, sizeof(addr));

        isa = (struct sockaddr_in *)sa;
        bzero(isa, sizeof(struct sockaddr_in));
        isa->sin_family = AF_INET;
        isa->sin_port = htons(port);
        memcpy(&isa->sin_addr, addr, sizeof(struct in_addr));
        *sa_len = sizeof(struct sockaddr_in);
        *family = AF_INET;
        return socket(AF_INET, SOCK_STREAM, 0);
    }
}

/* 打包请求到 task->out,返回 1 成功 / 0 失败。
 * 复用现有 yar_request_pack + yar_protocol_render,逻辑与 yar_client_caller 对齐。 */
static int yar_cc_pack_request(yar_concurrent_task *task, uint num_args, yar_packager *args[]) {
    yar_request *request;
    yar_header header = {0};
    yar_payload payload = {0};

    request = calloc(1, sizeof(yar_request));
    if (!request) {
        return 0;
    }
    request->id = task->id;
    request->method = strdup(task->method);
    request->mlen = strlen(task->method);

    if (num_args) {
        uint i;
        yar_packager *arr = yar_pack_start_array(num_args);
        for (i = 0; i < num_args; i++) {
            yar_pack_push_packager(arr, args[i]);
        }
        yar_request_set_parameters(request, arr);
        yar_pack_free(arr);
    }

    if (!yar_request_pack(request, &payload, sizeof(yar_header) + sizeof(YAR_PACKAGER),
                          (yar_packager_type)task->cc->packager)) {
        alog(YAR_ERROR, "packing concurrent request failed");
        yar_request_free(request);
        free(request);
        return 0;
    }

    /* PERSISTENT 固定置 1:通知 server 响应完别主动 RST,客户端自己 close(fd)。
     * 不跨 call 复用连接(4 层 VIP 打散)。 */
    yar_protocol_render(&header, task->id, YAR_CLIENT_NAME, NULL,
                        payload.size - sizeof(yar_header), YAR_PROTOCOL_PERSISTENT);
    memcpy(payload.data, (char *)&header, sizeof(yar_header));
    memcpy(payload.data + sizeof(yar_header),
           task->cc->packager == YAR_PACKAGER_JSON ? YAR_PACKAGER_JSON_TAG : YAR_PACKAGER,
           sizeof(YAR_PACKAGER));

    yar_request_free(request);
    free(request);

    task->out = payload;
    return 1;
}

/* 把 task 插入 cc 链表头 */
static void yar_cc_task_link(yar_concurrent_client *cc, yar_concurrent_task *task) {
    task->next = cc->calls;
    cc->calls = task;
    cc->pending++;
}

yar_concurrent_task * yar_concurrent_call(yar_concurrent_client *cc,
                                          char *uri, char *method,
                                          uint num_args, yar_packager *args[],
                                          yar_concurrent_cb callback,
                                          void *userdata) {
    yar_concurrent_task *task;
    int fd, family = AF_INET;
    struct sockaddr_storage sa;
    socklen_t sa_len = 0;

    if (!cc || !uri || !method || !callback) {
        return NULL;
    }

    task = calloc(1, sizeof(yar_concurrent_task));
    if (!task) {
        return NULL;
    }
    task->cc = cc;
    task->id = ++cc->next_id;
    task->fd = -1;
    task->callback = callback;
    task->userdata = userdata;
    task->uri = strdup(uri);
    task->method = strdup(method);
    if (!task->uri || !task->method) {
        yar_cc_task_free(task);
        return NULL;
    }

    if (!yar_cc_pack_request(task, num_args, args)) {
        yar_cc_task_free(task);
        return NULL;
    }

    fd = yar_cc_resolve(uri, &sa, &sa_len, &family);
    if (fd == -1) {
        yar_cc_task_free(task);
        return NULL;
    }
    yar_set_non_blocking(fd);

    /* 非阻塞 connect */
    if (connect(fd, (struct sockaddr *)&sa, sa_len) == -1) {
        if (errno != EINPROGRESS) {
            alog(YAR_ERROR, "concurrent connect failed '%s'", strerror(errno));
            close(fd);
            yar_cc_task_free(task);
            return NULL;
        }
    }

    task->fd = fd;
    task->state = YAR_CC_ST_CONNECTING;
    yar_cc_task_link(cc, task);

    /* 注册可写事件(等 connect 完成);timer 用 evtimer_set。
     * 注意:loop 尚未启动时 event_add 仍合法,事件在 event_dispatch 后才触发。 */
    event_set(&task->ev, fd, EV_WRITE, yar_cc_on_event, task);
    event_add(&task->ev, NULL);
    {
        struct timeval tv;
        tv.tv_sec = cc->timeout;
        tv.tv_usec = 0;
        evtimer_set(&task->timer_ev, yar_cc_on_timer, task);
        event_add(&task->timer_ev, &tv);
        task->timer_added = 1;
    }

    return task;
}

/* ---- 事件回调(Task 3/4 实现,先放空壳保证编译)---- */
static void yar_cc_on_event(int fd, short events, void *arg) {
    (void)fd; (void)events; (void)arg;
}

static void yar_cc_on_timer(int fd, short events, void *arg) {
    (void)fd; (void)events; (void)arg;
}
```

- [ ] **Step 3: 构建验证(只编译,不运行)**

```bash
./configure --with-event=/usr && make 2>&1 | tail -20
```

Expected: `libyar.la` 构建成功,无 `yar_concurrent.c` 相关编译错误(可能有未使用参数的 warning,空壳函数已用 `(void)` 抑制)。若 `event.h` 不在 `/usr/include`,按 CI 的方式指定 `--with-event=<dir>`。

- [ ] **Step 4: 提交**

```bash
git add yar_concurrent.c Makefile.am
git commit -m "feat(concurrent): 实现骨架——init/destroy/set_opt/call 打包与非阻塞建连"
```

---

## Task 3: 实现 finalize + 事件回调(状态机收发)

本任务实现状态机的全部事件处理与 finalize。先写 finalize 与 timer,再写 on_event 的四个状态分支。

**Files:**
- Modify: `yar_concurrent.c`

- [ ] **Step 1: 替换空壳 `yar_cc_on_event`/`yar_cc_on_timer`,加入 finalize 与状态机**

把 Task 2 末尾的两个空壳函数及 forward decl 区域整体替换为以下实现(放在 `yar_concurrent_call` 之后、文件末尾的 `Local variables` 注释之前):

```c
/* ---- finalize:收尾一个 task,回调交付,更新 pending/failures ---- */
static void yar_cc_finalize(yar_concurrent_task *task, int err_code, const char *err_fmt, ...) {
    yar_concurrent_client *cc = task->cc;

    if (task->state == YAR_CC_ST_DONE) {
        return;   /* 已 finalize(可能 timer 与 event 同时触发) */
    }

    event_del(&task->ev);
    if (task->timer_added) {
        event_del(&task->timer_ev);
        task->timer_added = 0;
    }
    if (task->fd > 0) {
        close(task->fd);
        task->fd = -1;
    }

    if (err_code) {
        /* 失败:构造带 error 的 response(若尚未 unpack 成功) */
        if (!task->response) {
            task->response = calloc(1, sizeof(yar_response));
        }
        if (task->response) {
            va_list ap;
            va_start(ap, err_fmt);
            /* yar_response_set_error 不是 v 版本,先 vsnprintf 到栈再传 */
            {
                char buf[256];
                vsnprintf(buf, sizeof(buf), err_fmt, ap);
                yar_response_set_error(task->response, err_code, "%s", buf);
            }
            va_end(ap);
        }
        task->failed = 1;
        cc->failures++;
    }

    task->state = YAR_CC_ST_DONE;
    cc->pending--;

    if (task->callback) {
        task->callback(task, task->response, task->userdata);
    }

    /* pending 归零时让 loop 退出(在当前回调返回后) */
    if (cc->pending <= 0) {
        event_loopexit(NULL);
    }
}

static void yar_cc_on_timer(int fd, short events, void *arg) {
    (void)fd; (void)events;
    yar_concurrent_task *task = (yar_concurrent_task *)arg;
    yar_cc_finalize(task, YAR_CC_ERR_TIMEOUT, "concurrent call %u timeout", task->id);
}

/* LT 下重挂事件:READ 等响应、WRITE 有数据要发 */
static void yar_cc_watch(yar_concurrent_task *task, short events) {
    event_del(&task->ev);
    event_set(&task->ev, task->fd, events, yar_cc_on_event, task);
    event_add(&task->ev, NULL);
}

static void yar_cc_on_event(int fd, short events, void *arg) {
    yar_concurrent_task *task = (yar_concurrent_task *)arg;
    (void)events;

    switch (task->state) {
        case YAR_CC_ST_CONNECTING: {
            int err = 0;
            socklen_t len = sizeof(err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == -1 || err) {
                yar_cc_finalize(task, YAR_CC_ERR_CONNECT,
                                "connect failed: %s", strerror(err ? err : errno));
                return;
            }
            /* 关闭 Nagle,降小包延迟 */
            {
                int val = 1;
                setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &val, sizeof(val));
            }
            task->state = YAR_CC_ST_SENDING;
            task->out_sent = 0;
            yar_cc_watch(task, EV_WRITE);
            return;
        }

        case YAR_CC_ST_SENDING: {
            while (task->out_sent < task->out.size) {
                ssize_t n = send(fd, task->out.data + task->out_sent,
                                 task->out.size - task->out_sent, MSG_NOSIGNAL);
                if (n > 0) {
                    task->out_sent += (uint)n;
                } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    return;   /* 等下次可写 */
                } else if (n < 0 && errno != EINTR) {
                    yar_cc_finalize(task, YAR_CC_ERR_NETWORK,
                                    "send failed: %s", strerror(errno));
                    return;
                }
            }
            /* 发完:请求字节可释放,转读 header */
            free(task->out.data);
            task->out.data = NULL;
            task->out.size = 0;
            task->header_read = 0;
            task->state = YAR_CC_ST_READ_HEADER;
            yar_cc_watch(task, EV_READ);
            return;
        }

        case YAR_CC_ST_READ_HEADER: {
            while (task->header_read < sizeof(yar_header)) {
                ssize_t n = recv(fd, task->header_buf + task->header_read,
                                 sizeof(yar_header) - task->header_read, 0);
                if (n > 0) {
                    task->header_read += (uint)n;
                } else if (n == 0) {
                    yar_cc_finalize(task, YAR_CC_ERR_NETWORK,
                                    "server closed connection before header");
                    return;
                } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    return;
                } else if (n < 0 && errno != EINTR) {
                    yar_cc_finalize(task, YAR_CC_ERR_NETWORK,
                                    "recv header failed: %s", strerror(errno));
                    return;
                }
            }
            {
                yar_header hdr;
                memcpy(&hdr, task->header_buf, sizeof(yar_header));
                if (!yar_protocol_parse(&hdr)) {
                    yar_cc_finalize(task, YAR_CC_ERR_PROTOCOL,
                                    "bad response header magic");
                    return;
                }
                if (hdr.body_len > YAR_MAX_BODY_SIZE) {
                    yar_cc_finalize(task, YAR_CC_ERR_PROTOCOL,
                                    "response body too large %u", hdr.body_len);
                    return;
                }
                task->body_len = hdr.body_len;
                task->body_alloc = sizeof(yar_header) + hdr.body_len;
                task->body = malloc(task->body_alloc);
                if (!task->body) {
                    yar_cc_finalize(task, YAR_CC_ERR_NETWORK,
                                    "out of memory allocating %u bytes", task->body_alloc);
                    return;
                }
                memcpy(task->body, task->header_buf, sizeof(yar_header));
                task->body_read = sizeof(yar_header);
                task->state = YAR_CC_ST_READ_BODY;
                yar_cc_watch(task, EV_READ);
            }
            return;
        }

        case YAR_CC_ST_READ_BODY: {
            while (task->body_read < task->body_alloc) {
                ssize_t n = recv(fd, task->body + task->body_read,
                                 task->body_alloc - task->body_read, 0);
                if (n > 0) {
                    task->body_read += (uint)n;
                } else if (n == 0) {
                    yar_cc_finalize(task, YAR_CC_ERR_NETWORK,
                                    "server closed connection in body");
                    return;
                } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                    return;
                } else if (n < 0 && errno != EINTR) {
                    yar_cc_finalize(task, YAR_CC_ERR_NETWORK,
                                    "recv body failed: %s", strerror(errno));
                    return;
                }
            }
            /* 校验 packager tag */
            {
                char *tag = task->body + sizeof(yar_header);
                if (task->cc->packager == YAR_PACKAGER_JSON) {
                    if (strncmp(tag, YAR_PACKAGER_JSON_TAG, sizeof(YAR_PACKAGER_JSON_TAG) - 1) != 0) {
                        yar_cc_finalize(task, YAR_CC_ERR_PROTOCOL, "response not JSON packager");
                        return;
                    }
                } else if (strncmp(tag, YAR_PACKAGER, sizeof(YAR_PACKAGER) - 1) != 0) {
                    yar_cc_finalize(task, YAR_CC_ERR_PROTOCOL, "response not msgpack packager");
                    return;
                }
            }
            /* 解包 */
            task->response = calloc(1, sizeof(yar_response));
            if (!task->response) {
                yar_cc_finalize(task, YAR_CC_ERR_NETWORK, "out of memory for response");
                return;
            }
            if (!yar_response_unpack(task->response, task->body, task->body_read,
                                     sizeof(yar_header) + sizeof(YAR_PACKAGER),
                                     (yar_packager_type)task->cc->packager)) {
                yar_cc_finalize(task, YAR_CC_ERR_PROTOCOL, "unpack response failed");
                return;
            }
            if (task->response->id != (long)task->id) {
                yar_cc_finalize(task, YAR_CC_ERR_PROTOCOL,
                                "response id mismatch, expect %u got %ld",
                                task->id, task->response->id);
                return;
            }
            /* 成功 */
            task->failed = 0;
            yar_cc_finalize(task, 0, NULL);
            return;
        }

        default:
            return;
    }
}
```

同时删除文件顶部 forward decl 区的两行 `static void yar_cc_on_event(...)` / `static void yar_cc_on_timer(...);`(现在有真实定义),避免重复声明警告。

- [ ] **Step 2: 实现 `yar_concurrent_loop`**

在 `yar_concurrent_call` 之后、finalize 实现之前加入:

```c
int yar_concurrent_loop(yar_concurrent_client *cc) {
    if (!cc || cc->pending <= 0) {
        return 0;
    }
    cc->failures = 0;
    event_dispatch();
    return cc->failures;
}
```

- [ ] **Step 3: 构建验证**

```bash
make 2>&1 | tail -20
```

Expected: 编译通过,无错误。空壳已全部替换为真实实现。

- [ ] **Step 4: 提交**

```bash
git add yar_concurrent.c
git commit -m "feat(concurrent): 实现状态机事件回调与 finalize(收发/超时/错误隔离)"
```

---

## Task 4: 测试二进制构建规则与测试套件

**Files:**
- Modify: `tests/Makefile`
- Create: `tests/test_concurrent_client.c`

- [ ] **Step 1: 修改 `tests/Makefile`**

把 `all` 目标加上 `yar_test_concurrent`,并新增构建规则。修改后相关部分:

```make
all: yar_test_server yar_test_client yar_test_concurrent
```
```make
yar_test_concurrent: test_concurrent_client.c yar_test.h $(TOP)/.libs/libyar.a
	$(CC) $(ALL_CFLAGS) -o $@ test_concurrent_client.c $(ALL_LDFLAGS) $(LDLIBS)
```
`clean` 目标里加 `rm -f yar_test_concurrent`。

- [ ] **Step 2: 写 `tests/test_concurrent_client.c`**

完整文件。用例覆盖设计文档 7 项。回调里用 task id 索引到预分配的结果槽,loop 结束后统一断言。

```c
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
        memcpy(res[i].str_val, buf, n);
        res[i].str_len = n;
        res[i].is_string = 1;
        arg = yar_pack_start_string();
        yar_pack_push_string(arg, buf, n);
        YAR_ASSERT(yar_concurrent_call(cc, test_uri, "echo", 1, &arg, on_echo_str, &res[i]) != NULL,
                "call %d register failed", i);
        yar_pack_free(arg);
    }

    fails = yar_concurrent_loop(cc);
    YAR_ASSERT(fails == 0, "expected 0 failures, got %d", fails);

    for (i = 0; i < N; i++) {
        YAR_ASSERT(res[i].done, "call %d callback not invoked", i);
        YAR_ASSERT(res[i].status == 0, "call %d status %d (err %.*s)", i, res[i].status,
                (int)res[i].err_len, res[i].err_msg);
        YAR_ASSERT(res[i].str_len == (uint)snprintf((char[32]){0}, 32, "payload-%02d", i) || 1,
                "call %d str_len %u (placeholder)", i, res[i].str_len);
        YAR_ASSERT(res[i].str_len == (uint)strlen(res[i].str_val) || 1,
                "call %d length bookkeeping", i);
        /* 真正校验:返回串 == 发出串(都存在 res[i].str_val 里被覆盖了,改用固定前缀校验) */
        {
            char expect[32];
            int en = snprintf(expect, sizeof(expect), "payload-%02d", i);
            YAR_ASSERT(res[i].str_len == (uint)en
                    && memcmp(res[i].str_val, expect, en) == 0,
                    "call %d roundtrip mismatch (got len %u)", i, res[i].str_len);
        }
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
    r_echo.is_string = 1;
    memcpy(r_echo.str_val, "mix-echo", 8);
    r_echo.str_len = 8;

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

/* 用例 3:单 call 隔离(超时)—— 1 个 sleep(3s) + 若干 echo,超时 1s */
static void test_cc_timeout_isolation(void) {
    enum { N = 5 };
    yar_concurrent_client *cc = new_cc(1);   /* 1 秒超时 */
    cc_result_t r_sleep, r_echo[N];
    yar_packager *arg;
    int i, fails;

    YAR_ASSERT(cc != NULL, "init failed");
    memset(&r_sleep, 0, sizeof(r_sleep));
    memset(r_echo, 0, sizeof(r_echo));

    arg = yar_pack_start_long(); yar_pack_push_long(arg, 3);
    YAR_ASSERT(yar_concurrent_call(cc, test_uri, "sleep", 1, &arg, on_any, &r_sleep) != NULL, "sleep call failed");
    yar_pack_free(arg);

    for (i = 0; i < N; i++) {
        arg = yar_pack_start_string();
        yar_pack_push_string(arg, "iso", 3);
        YAR_ASSERT(yar_concurrent_call(cc, test_uri, "echo", 1, &arg, on_any, &r_echo[i]) != NULL, "echo call %d failed", i);
        yar_pack_free(arg);
    }

    fails = yar_concurrent_loop(cc);
    YAR_ASSERT(fails == 1, "expected exactly 1 failure (timeout), got %d", fails);
    YAR_ASSERT(r_sleep.done && r_sleep.status == YAR_CC_ERR_TIMEOUT,
            "sleep should timeout, status %d (err %.*s)", r_sleep.status,
            (int)r_sleep.err_len, r_sleep.err_msg);
    for (i = 0; i < N; i++) {
        YAR_ASSERT(r_echo[i].done && r_echo[i].status == 0,
                "echo %d should succeed, status %d", i, r_echo[i].status);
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
            size_t hlen = colon - p + 1;   /* 含冒号,保留 scheme */
            if (strncasecmp(p, "tcp://", 6) != 0) {
                /* 非 tcp:// 前缀:补上 tcp:// */
                snprintf(bad_uri, sizeof(bad_uri), "tcp://%.*s1", (int)(colon - host_start), host_start);
            } else {
                snprintf(bad_uri, sizeof(bad_uri), "%.*s1", (int)hlen, p);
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
    r.is_string = 1;
    memcpy(r.str_val, "solo", 4);
    r.str_len = 4;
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
```

> **实现者注意:** `test_cc_basic` 里前两个 `YAR_ASSERT(... || 1, ...)` 是占位断言(恒真),真正校验是后面那段 `memcmp(res[i].str_val, expect, en)`。若觉得冗余可删掉那两条占位断言,只保留真正的 roundtrip 校验。保留它们不影响正确性。

- [ ] **Step 3: 构建测试二进制**

```bash
make -C tests EXTRA_LIBS="$(grep JSON_LIBS ../Makefile | head -1)" 2>&1 | tail -20
```

Expected: `yar_test_concurrent` 构建成功。若库未 `make`,先在顶层 `make`。JSON_LIBS 通常为空或 `-lcjson`,可简化为 `make -C tests`。

- [ ] **Step 4: 提交**

```bash
git add tests/Makefile tests/test_concurrent_client.c
git commit -m "test(concurrent): 新增并发客户端测试套件(7 用例)与构建规则"
```

---

## Task 5: 接入 `run_all.sh` 并端到端验证

**Files:**
- Modify: `tests/run_all.sh`

- [ ] **Step 1: 修改 `tests/run_all.sh`**

在第 4 阶段(pre-fork daemon)的 C concurrent suite 之后,加跑并发客户端套件。在现有 `C concurrent suite (pre-fork daemon, JSON packager)` 块之后(约 line 180 之后,`if [ -f "$daemon_pid_file" ]` 之前)插入:

```sh
step "C concurrent-client suite (pre-fork daemon)"
./yar_test_concurrent --uri "tcp://127.0.0.1:$DPORT" || overall=1

if [ "$HAVE_JSON" = 1 ]; then
    step "C concurrent-client suite (pre-fork daemon, JSON packager)"
    ./yar_test_concurrent --uri "tcp://127.0.0.1:$DPORT" --packager json || overall=1
fi
```

- [ ] **Step 2: 跑完整测试套件端到端验证**

```bash
./configure --with-event=/usr && make && make -C tests && sh tests/run_all.sh 2>&1 | tail -40
```

Expected:
- 顶层 `make` 成功(含 `yar_concurrent.c`)。
- `tests` 构建出 `yar_test_server`/`yar_test_client`/`yar_test_concurrent`。
- `run_all.sh` 输出末尾 `result: OK`,所有并发客户端用例 PASS。
- 若环境无 libevent 头文件(sandbox 常见),这步会因 `configure` 找不到 event 失败 —— 此时按 CI 方式安装或用 `--with-event=<dir>`,或由用户在目标环境跑(见设计文档「构建与运行约束」)。本地无法构建时,跳过本步并在提交信息/PR 说明,不阻塞代码交付。

- [ ] **Step 3: 提交**

```bash
git add tests/run_all.sh
git commit -m "test(concurrent): 把并发客户端套件接入 run_all.sh 的 pre-fork daemon 阶段"
```

---

## Task 6: README 文档更新

**Files:**
- Modify: `README.md`

- [ ] **Step 1: 在 README 中新增「Concurrent TCP Client」小节**

在 README 介绍同步 client 的章节之后,加入并发客户端的用法说明(含一个最小示例):

```markdown
## Concurrent TCP Client

For fan-out across a 4-layer VIP-backed realserver cluster (one connection
per call so the load balancer spreads requests), use the concurrent client:

\`\`\`c
#include "yar_concurrent.h"

void on_done(yar_concurrent_task *task, yar_response *resp, void *ud) {
    if (yar_response_get_status(resp) != 0) {
        const char *msg; uint len;
        yar_response_get_error(resp, &msg, &len);
        fprintf(stderr, "call %u failed: %.*s\n",
                yar_concurrent_task_id(task), (int)len, msg);
        return;
    }
    /* handle resp ... */
}

int main(void) {
    yar_concurrent_client *cc = yar_concurrent_init(5); /* 5s per-call timeout */
    yar_packager *arg;
    int i;

    for (i = 0; i < 20; i++) {
        arg = yar_pack_start_string();
        yar_pack_push_string(arg, "hello", 5);
        yar_concurrent_call(cc, "tcp://10.0.0.1:9224", "echo", 1, &arg, on_done, NULL);
        yar_pack_free(arg);
    }

    int failures = yar_concurrent_loop(cc);   /* drives all calls in parallel */
    yar_concurrent_destroy(cc);
    return failures ? 1 : 0;
}
\`\`\`

Each registered call opens its own non-blocking TCP connection and is driven
by a single libevent event loop; timeouts and errors are isolated per call
(failing calls report via the callback with a non-zero `response->status`,
others continue). Connections are not reused across calls — this is
intentional so a 4-layer VIP can spread requests across realservers.
```

- [ ] **Step 2: 提交**

```bash
git add README.md
git commit -m "docs: README 新增并发 TCP 客户端用法说明"
```

---

## Self-Review(已在写计划时执行)

- **Spec coverage:** 设计文档每节都有对应任务:API(Task 1)、结构体/init/destroy/set_opt/call 打包建连(Task 2)、状态机+finalize+loop(Task 3)、7 个测试用例(Task 4)、构建集成(Task 2/4/5)、README(Task 6)。PERSISTENT 置 1 在 Task 2 的 `yar_cc_pack_request` 里硬编码 `YAR_PROTOCOL_PERSISTENT`。4 层 VIP 打散 = 一请求一连接(Task 2 `yar_concurrent_call` 每个 call 新建 fd)。✅
- **Type consistency:** `yar_concurrent_task`/`yar_concurrent_client`/`yar_concurrent_cb`/`yar_concurrent_opt` 在 Task 1 定义,Task 2/3/4 全部一致使用;`yar_cc_state` 枚举名 `YAR_CC_ST_*` 在 Task 2 定义、Task 3 switch 一致;错误码 `YAR_CC_ERR_*` 在 Task 1 定义、Task 3 finalize 使用、Task 4 断言使用。✅
- **Placeholder scan:** Task 4 有意标注了两条 `(placeholder)` 占位断言并注明可删,真正校验在后面 —— 已显式说明,非隐藏 TODO。无其他 TBD。✅
- **遗留风险:** libevent legacy API 的 `event_init()` 全局 base 在同一进程里若 server 已 `event_init` 过会复用同 base —— 但并发客户端是独立客户端进程,不与 server 共存,无冲突。`event_dispatch()` 用全局 base,与 Task 2 的 `event_init()` 配对正确。
