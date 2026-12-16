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
#include <stdarg.h>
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
#include "yar_client.h"       /* YAR_CLIENT_NAME */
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

/* ---- helpers ---- */

/* forward decls:回调实现在文件末尾,call/loop/watch 在前引用 */
static void yar_cc_on_event(int fd, short events, void *arg);
static void yar_cc_on_timer(int fd, short events, void *arg);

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

int yar_concurrent_loop(yar_concurrent_client *cc) {
    if (!cc || cc->pending <= 0) {
        return 0;
    }
    cc->failures = 0;
    event_dispatch();
    return cc->failures;
}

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
        /* 失败:构造带 error 的 response。若 response 已存在(如 READ_BODY 里
         * unpack 成功后 id 不匹配、或 unpack 中途失败),其 error/buffer/payload
         * 字段可能已被填充 —— 直接复用会让 yar_response_set_error 覆盖并泄漏
         * 旧 error,且把半成品数据交给回调。故整体释放后重新分配一个干净的。 */
        if (task->response) {
            yar_response_free(task->response);
            /* 注意:不 free(task->response) 结构体本身,下面原地复用为干净 response */
            memset(task->response, 0, sizeof(yar_response));
        } else {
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
                    event_add(&task->ev, NULL);   /* one-shot: re-arm for next writable */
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
                    event_add(&task->ev, NULL);   /* one-shot: re-arm for next readable */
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
                /* body 至少要容纳 8 字节 packager tag,否则后续 tag 校验会越界读 */
                if (hdr.body_len < sizeof(YAR_PACKAGER)) {
                    yar_cc_finalize(task, YAR_CC_ERR_PROTOCOL,
                                    "response body too small %u", hdr.body_len);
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
                    event_add(&task->ev, NULL);   /* one-shot: re-arm for next readable */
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
