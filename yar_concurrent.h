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
#include "yar_pack.h"
#include "yar_response.h"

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
