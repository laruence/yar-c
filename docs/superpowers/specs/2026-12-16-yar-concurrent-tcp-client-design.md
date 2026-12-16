# Yar C 并发客户端(TCP 多路复用)设计

日期: 2026-12-16
分支: `real_concurrent_tcp`

## 背景与目标

现有 `yar_client`(C 库 `libyar`)是**同步、单连接、阻塞式** TCP 客户端:一次 `client->call`
占用一个 fd,串行完成「发请求 → 读响应」。库里的「并发」测试(`tests/test_client.c` 的
`test_concurrent`、`tests/php/010-concurrent.php`)都是 `fork()` 出多个独立同步客户端,
并非真正的 I/O 多路复用。

PHP 侧的 `Yar_Concurrent_Client` 基于 `curl_multi` 实现 HTTP 并发,但 C 客户端调的是 TCP
Yar 服务,没有对等物。本设计在 C 库中新增一个**真正的并发 TCP 客户端**:一个 libevent
event loop 同时驱动 N 个非阻塞连接并行收发。

### 参考实现

内网 kwdt 项目(`git.intra.weibo.com/manage/kwdt`,`master4` 分支)的
`src/test/kwdt_bench.c` 已有一套成熟的 epoll 并发客户端(`async_check` / `async_collect`),
状态机与本设计一致:`ASYNC_CONNECTING → ASYNC_SENDING → ASYNC_RECV_HEADER → ASYNC_RECV_BODY`,
一连接一请求、错误隔离重连、`YAR_PROTOCOL_PERSISTENT` 置 1。本设计吸收其状态机骨架与若干
实战细节(见下),差异在于:

- **底层**:kwdt 用 epoll(benchmark 工具,轻量直接);本设计用 libevent(server.c 已依赖、
  跨平台、API 统一)。libevent 默认 level-triggered,与 kwdt 的 LT epoll 语义一致,故 kwdt
  的 LT 教训同样适用。
- **连接复用**:kwdt 在同一连接上领下一个请求继续发(它连固定单机 benchmark server,无需
  打散);本设计一请求一连接(4 层 VIP 打散,见下),**不复用**。
- **API 形态**:kwdt 是 benchmark 内嵌逻辑(无通用 API);本设计抽出通用 `call`/`loop` API 供
  业务使用。

### 关键决策(已与用户确认)

| 维度 | 选择 |
|---|---|
| 并发模型 | 多连接非阻塞多路复用(单 event loop 驱动 N 个连接) |
| API 风格 | PHP 风格:`call` 注册 + `loop` 驱动,带回调 |
| event loop | 复用 libevent(server.c 已依赖) |
| 连接映射 | 一请求一连接(N 个 call = N 条连接) |
| connect 方式 | 非阻塞 `connect`(`EINPROGRESS`)并入 loop,连接阶段也并行握手,摊薄建连开销 |
| 错误/超时 | 单 call 隔离:超时/失败只影响自己,回调里拿到 `status!=0` 的 response,其他在途 call 继续 |
| packager 粒度 | 全局设置(整个并发客户端一个 packager) |
| 类型命名 | 类型 `yar_concurrent_task`,函数 `yar_concurrent_call` |
| 失败回调 | 回调总能拿到 `response`(失败时客户端构造 `status!=0` + `error`) |
| PERSISTENT 位 | `YAR_PROTOCOL_PERSISTENT` 固定置 1(仅防 server 响应后提前 RST 干扰客户端读完),task finalize 时客户端自己 `close(fd)`,**不跨 call 复用连接** |

### 为什么一请求一连接(打散优先)

目标服务位于 **4 层 VIP(LVS / 四层负载均衡)后的 TCP realserver 集群**。4 层 VIP 按**连接**
做分发:每条新 TCP 连接被负载均衡到后端某台 realserver,连接建立后该连接上所有请求都落到
同一台。因此「连接复用」与「请求打散」在 4 层 VIP 下**互斥**——一条连接绑定一台 realserver,
复用连接 = 反复打同一台;打散 = 每次新连接。

用户明确诉求是**请求尽可能打散到多台 realserver**,故采用一请求一连接:N 个并发 call 开
N 条连接,VIP 充分打散。建连开销由非阻塞 `connect` 并入 loop、所有连接并行握手来摊薄
(非串行握手)。

`YAR_PROTOCOL_PERSISTENT` 置 1 与上游持久语义在「位值」上一致,但**意图不同**:此处仅用于
通知 server「响应完别主动 RST」,让客户端能干净读完整个响应再自己 `close(fd)`,**不**表示
跨 call 复用该连接。这与同步 `yar_client` 在 `YAR_PERSISTENT_LINK=1` 下的行为(连接跨 call
复用)有意区分。

## 总体架构

新增独立模块 `yar_concurrent.c` / `yar_concurrent.h`,与现有同步 `yar_client` 并存,
**不改动同步客户端**。核心是一个单线程 libevent event loop,「注册 call → 驱动 loop →
回调交付」三段式。

```
应用层:
  cc = yar_concurrent_init(timeout)
  yar_concurrent_set_opt(cc, YAR_CC_PACKAGER, &packager)
  yar_concurrent_call(cc, uri, method, args, n, cb, userdata)   // 注册,立即返回 task
  ... (可注册多个)
  yar_concurrent_loop(cc)          // 驱动直到全部完成
  yar_concurrent_destroy(cc)
```

每个 `call` 映射到一个独立的非阻塞 TCP 连接(一请求一连接)。连接建立、发送、读取三个
阶段全部挂在 libevent 事件上,在同一个 loop 里并行推进 N 个连接。

## 公共 API(`yar_concurrent.h`)

```c
#ifndef YAR_CONCURRENT_H
#define YAR_CONCURRENT_H

#include "yar_response.h"
#include "yar_pack.h"

typedef struct _yar_concurrent_task    yar_concurrent_task;
typedef struct _yar_concurrent_client  yar_concurrent_client;

typedef enum {
    YAR_CC_PACKAGER = 1   /* 值取 YAR_PACKAGER_MSGPACK / YAR_PACKAGER_JSON */
} yar_concurrent_opt;

/* 成功失败都回调;失败时 response->status != 0 且带 error */
typedef void (*yar_concurrent_cb)(yar_concurrent_task *task,
                                  yar_response *response,
                                  void *userdata);

/* 创建/销毁;timeout=0 用内部默认(5 秒) */
yar_concurrent_client * yar_concurrent_init(int timeout);
int  yar_concurrent_set_opt(yar_concurrent_client *cc,
                            yar_concurrent_opt opt, void *val);
void yar_concurrent_destroy(yar_concurrent_client *cc);

/* 注册一个调用:打包请求、发起非阻塞 connect,立即返回 task(打包/socket 失败返回 NULL)。
   args/num_args 语义同现有 client->call。uri/method 内部 strdup,注册后调用方可释放。
   一旦 connect 成功发起(EINPROGRESS),后续成败都走回调。 */
yar_concurrent_task * yar_concurrent_call(yar_concurrent_client *cc,
                                          char *uri, char *method,
                                          uint num_args, yar_packager *args[],
                                          yar_concurrent_cb callback,
                                          void *userdata);

/* 驱动 event loop 直到所有已注册 call 完成。返回失败(0)的 task 数;全成功返回 0。 */
int  yar_concurrent_loop(yar_concurrent_client *cc);

/* 便捷访问 */
uint yar_concurrent_task_id(yar_concurrent_task *task);

#endif
```

设计取舍:
- 结构体定义藏在 `.c` 里,不暴露字段,只给访问器(`task_id`),避免调用方依赖内部布局。
- `yar_concurrent_call` 在注册时就把请求打包好并 `connect`,loop 一启动所有连接并行握手。
- **重入约束**(写入头文件注释):回调里禁止再次调用 `yar_concurrent_call` / `loop`;
  要批量就先注册完再 `loop`。

## 核心数据结构

```c
typedef enum {
    YAR_CC_ST_CONNECTING,   /* 非阻塞 connect 进行中,等可写 */
    YAR_CC_ST_SENDING,      /* 请求体发送中,等可写 */
    YAR_CC_ST_READ_HEADER,  /* 读 82 字节 header,等可读 */
    YAR_CC_ST_READ_BODY,    /* 读 body,等可读 */
    YAR_CC_ST_DONE          /* 已完成(成功或失败),待/已回调 */
} yar_cc_state;

struct _yar_concurrent_task {
    uint                 id;          /* 请求 id,匹配响应 */
    int                  fd;
    yar_cc_state         state;
    struct event         ev;          /* 单事件,读写按状态切换 */
    struct event         timer_ev;    /* 单 call 超时 */

    char                *uri;
    char                *method;
    yar_payload          out;         /* 已打包请求(header+packager tag+body) */
    uint                 out_sent;

    char                 header_buf[sizeof(yar_header)];
    uint                 header_read;
    char                *body;        /* 接收缓冲(header+body) */
    uint                 body_alloc;
    uint                 body_read;
    uint                 body_len;

    yar_concurrent_cb    callback;
    void                *userdata;
    yar_response        *response;    /* 成功用 unpack 出的,失败用构造的 */
    int                  failed;      /* 1 表示失败,用于 loop 失败计数 */
    struct _yar_concurrent_client *cc;
    struct _yar_concurrent_task *next;   /* 链表 */
};

struct _yar_concurrent_client {
    struct event_base   *base;
    int                  packager;     /* YAR_PACKAGER_MSGPACK | YAR_PACKAGER_JSON */
    int                  timeout;      /* 默认单 call 超时(秒),0=内部默认 5 */
    yar_concurrent_task *calls;        /* 在途 call 链表 */
    int                  pending;      /* 未完成计数,loop 退出依据 */
    uint                 next_id;      /* 自增 id 生成器 */
    int                  failures;     /* loop 期间累计失败数,loop 返回值 */
};
```

要点:
- 一个 task 一个 `fd`、一个 `ev`、一个 `timer_ev`。`ev` 用 `event_assign` 在状态切换时
  `event_del` + 重挂读或写,避免同时挂读写两个事件互相竞争。
- `out` 在 `call` 注册时就打包好(复用现有 `yar_request_pack` + `yar_protocol_render`),
  loop 里只做字节搬运,不在事件回调里做打包/解包的内存分配。
- 单 call 超时用 libevent timer 事件,触发即认为该 task 失败,关闭其 fd、置 `DONE`、回调报错,
  不影响其他在途 call。

## 状态机与事件流转

```
yar_concurrent_call() 注册时:
  打包请求 → out(已完成)
  非阻塞 socket() + connect() → 通常 EINPROGRESS
  状态 = CONNECTING,event_add(ev, 可写),event_add(timer_ev, timeout)
         pending++

loop 中事件回调(on_event):
  CONNECTING + 可写:
    getsockopt(SO_ERROR) 检查连接结果
    失败 → finalize_error("connect failed: ...")
    成功 → 状态 = SENDING,把 ev 重挂为可写,开始写 out

  SENDING + 可写:
    send(out + out_sent, 剩余)
    EAGAIN → 留给下次可写
    写完 → 状态 = READ_HEADER,header_read=0,ev 重挂为可读
    对端错/EOF → finalize_error

  READ_HEADER + 可读:
    recv 补齐 header_buf 到 82 字节
    补齐 → yar_protocol_parse 校验 magic + body_len(≤ YAR_MAX_BODY_SIZE)
           malloc body(body_len + sizeof(yar_header)),拷入已读 header
           状态 = READ_BODY,body_read = sizeof(yar_header)
    超限/EOF → finalize_error

  READ_BODY + 可读:
    recv 补齐 body 到 body_len + sizeof(yar_header)
    补齐 → 校验 packager tag → yar_response_unpack → finalize_ok

timer_ev 到点:
  finalize_error("timeout")

finalize_*:
  event_del(ev); event_del(timer_ev); close(fd)
  成功:response = unpack 出的;失败:response = 构造的 status!=0 + error(用 yar_response_set_error)
  状态 = DONE,pending--,失败时 cc->failures++
  调用 callback(task, response, userdata)
  (loop 检测 pending==0 退出)
```

要点:
- `ev` 单事件复用,状态切换时 `event_del` + `event_assign` + `event_add` 重新指定读写。
- **LT 下避免空转**(吸收自 kwdt):libevent 默认 level-triggered,等响应期间只挂读事件,
  有数据要发时才加挂写事件;不要一次性常挂 `EV_READ|EV_WRITE`,否则空闲连接持续上报可写、
  loop 空转烧满一个核。
- **connect 失败走错误路径**(吸收自 kwdt):`CONNECTING` 状态收到可写后必须
  `getsockopt(SO_ERROR)` 检查;失败即 `finalize_error`,不能 continue,否则 LT 下 EPOLLERR
  反复上报、该 task 永不完成、loop 挂死。
- 超时绝对隔离:某 task 超时只关自己的 fd。
- EOF / 对端关连接统一走 `finalize_error`,带具体原因(connect failed / lost connection /
  read timeout / unpack failed / body too large)。
- finalize 后 task 仍挂在链表上,由 `yar_concurrent_destroy` 统一释放(回调里不 free)。
- **socket 选项**(吸收自 kwdt):`send` 带 `MSG_NOSIGNAL` 防 SIGPIPE;连接建立后设
  `TCP_NODELAY` 降小包延迟;fd 设 `O_NONBLOCK`。
- **header 长度护栏**(吸收自 kwdt):`body_len` 上限用 `YAR_MAX_BODY_SIZE`(10M);recv 缓冲
  起始按 header 大小预分配,超过 1M 才 realloc,避免小响应也 malloc 大块。

## 错误处理与生命周期

**单 call 隔离**:每个 task 的失败只影响自己——`event_del(ev)` + `event_del(timer_ev)` +
`close(fd)`,`pending--`,构造 `status != 0` 且 `error` 带具体原因的 `yar_response` 交给回调,
其他在途 task 继续。失败 `response` 用现有 `yar_response_set_error(response, code, fmt, ...)`
填充;`code` 用通用非零码(连接失败/超时/读错各一档),与 PHP-yar 错误码语义相容。

**资源生命周期**:
- task 注册后由 `cc` 链表持有;`yar_concurrent_destroy(cc)` 统一释放所有 task(含未 loop 完的、
  已 DONE 的)及其 `out.data` / `body` / `uri` / `method` / `response`。
- 回调里不 free task 或 response,调用方只读。回调返回后 response 由 destroy 回收。
- `yar_concurrent_call` 注册时若打包失败或 `socket()` 失败,直接返回 `NULL`(没进 loop,不产生
  回调);一旦 `connect` 成功发起(EINPROGRESS),后续成败都走回调。

**信号与重入**:
- loop 内部不安装信号处理器(libevent 默认行为),`EINTR` 在事件层由 libevent 处理。
- 回调里禁止再次调用 `yar_concurrent_call` / `loop`(不在事件回调中修改在途集合);要批量就先
  注册完再 loop。写入头文件注释。

**包格式校验**:响应 header 的 `magic`、`body_len ≤ YAR_MAX_BODY_SIZE`、packager tag 校验,沿用
`yar_client.c` 现有逻辑,失败即 `finalize_error`。复用而非重写,保证两个客户端行为一致。

**PERSISTENT 位**:`yar_protocol_render` 的 `reserved` 固定传 `YAR_PROTOCOL_PERSISTENT`,通知
server 响应完别主动 RST,由客户端在 task `finalize` 时自己 `close(fd)`。**此处不复用连接**
(理由见上文「为什么一请求一连接」),仅借用该位防 server 提前关连接导致客户端 `READ_BODY`
撞 `ECONNRESET`。task 超时被客户端单方面 close 时,server 侧连接由其 `YAR_READ_TIMEOUT`
回收(server 已有读超时清理),可接受。

## 测试策略

复用现有 `tests/` 框架,新增并发客户端测试,跑在已有 C 测试 server 上(同一 `--uri`),
**不新增 server 端能力**,全部用现有 `test_server.c` 已注册的 handler(`echo`/`add`/`sleep`/
`big`/`error`)。

新增测试用例(并入 `test_client.c` 加 `--concurrent-client` 子模式,或独立
`test_concurrent_client.c`):

1. **基础并发正确性** — 注册 N(如 20)个 `echo`,各自不同 payload,loop 后回调里按 task id
   校验返回值与自己的 payload 一致。验证并发不串包。
2. **多方法混合** — 一批 `echo` + 一批 `add`,回调里按 task 校验各自期望结果。
3. **单 call 隔离(超时)** — 1 个 `sleep`(server 睡 3s)+ 若干 `echo`,超时设 1s。期望:
   `sleep` 回调拿 `status!=0`(timeout),其余 `echo` 全成功;`loop` 返回 1。
4. **单 call 隔离(连接失败)** — 1 个指向未监听端口(`tcp://127.0.0.1:1`)的 call + 若干正常
   call。期望:失败那个回调拿 connect 错误,正常 call 全成功。
5. **大 payload 并发** — 几个 `big`(1M)+ 几个 `echo` 并发,校验大包在多路复用下不损坏
   (沿用 `check_big_response` 的逐字节校验思路)。
6. **packager 双跑** — msgpack 与 json 各跑一遍基础并发,验证打包层在并发路径上正确。
7. **空/单 call** — 注册 1 个 call 也能正常 loop 收到回调,不依赖「多个」才工作。

**构建集成**:
- `Makefile.am`:`libyar_la_SOURCES` 加 `yar_concurrent.c`,`include_HEADERS` 加
  `yar_concurrent.h`。
- `tests/Makefile`:加并发客户端测试二进制。
- `tests/run_all.sh`:在 C 测试套件里顺带跑并发客户端测试(同一 `--uri` 指向已起的 server)。

## 构建与运行约束

本仓库为 autotools C 项目,构建与 `make check` 测试在本地跑(构建 + 本地 C 单元测试套件,
不连任何内部 Kafka/MySQL/HDFS 等生产/预发资源)。若用户希望连测试 server 都不在本机跑,
可只交付代码 + 测试用例,由用户在目标环境验证。

## 不在本期范围(YAGNI)

- 连接复用 / 连接池(4 层 VIP 下与「请求打散」互斥,本期按用户诉求选打散;将来若后端是
  7 层或单机可加 opt 开启池化/复用)。
- 单连接流水线 pipelining(同样与 4 层 VIP 打散互斥;且需 server 侧支持单连接多在途请求)。
- HTTP/HTTPS 传输(本客户端只做 TCP Yar 协议)。
- 线程安全(单线程 event loop,多线程使用由调用方自行加锁)。
