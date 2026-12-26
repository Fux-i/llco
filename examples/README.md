# examples

每个文件是一个可以单独读、单独跑的场景。

| 文件 | 场景 | 关键 API | trace 里看什么（需 trace preset） |
| ---- | ---- | -------- | --------------------------------- |
| [run.cpp](run.cpp) | 提交任务的四种写法 | `run`、`sync_run` | 默认池（核数条）的 `engine-i` 轨道各跑一小段 |
| [chain.cpp](chain.cpp) | 三层嵌套与取值 | `task<T>`、`sync_wait` | 只有 `main` 一条轨道，嵌套切片都在这条线上 |
| [fanout.cpp](fanout.cpp) | 8 个子任务 fan-out + fan-in | `run`、`latch` | 观察 `child` 实际落在哪些 `engine-i` 轨道，父任务等 latch；不保证均分 |
| [resume_on.cpp](resume_on.cpp) | 跨 engine 继续执行 | `resume_on` | 同一段 `resume` 从 `engine-0` 换到 `engine-1` |
| [io_read.cpp](io_read.cpp) | 一次 io_uring read | `io::read`、`current_engine()` | engine 先阻塞，`::write` 之后协程被内核唤醒 |
| [echo_server.cpp](echo_server.cpp) | TCP 回显，accept 后交给 scheduler | `net::listener`、`net::connection`、`run_at` | `accept` 在 `engine-0`，echo 在首次领取任务的 engine 轨道，可能仍是 `engine-0` |
| [multishot_echo_server.cpp](multishot_echo_server.cpp) | 一次提交连续接入多个 TCP 连接 | `net::listener::accept_multishot` | 回调在 `engine-0` 上同步交付 fd，处理连接的协程由 scheduler 放置 |
| [udp_echo_server.cpp](udp_echo_server.cpp) | UDP 回显，按来源地址回复 | `net::udp_socket`、`recv_from`、`send_to` | 收发与取消都在 `engine-0` 上执行 |
| [trace.cpp](trace.cpp) | 给自己的代码加切片 | `trace::scope` | `pipeline/load/compute` 嵌在 engine 的 `resume` 里 |

## 构建与运行

```bash
cmake --preset default
cmake --build --preset default
./build/bin/fanout
```

默认构建不会产生 `trace.json`。要看上表的 `engine-i` 轨道和 `resume` 切片，必须用 trace preset 构建——`scripts/trace.sh` 会配置好再跑：

```bash
scripts/trace.sh fanout   # 产物在 build/_trace/traces/fanout/trace.json
```

把 `trace.json` 拖进 <https://ui.perfetto.dev> 就能看到每条线程的时间轴（文件已在 `.gitignore` 里）。

> `scripts/trace.sh echo_server` 默认会自己演一段会话（3 条连接、8 条消息）再生成 `trace.json`；想自己用 `nc 127.0.0.1 7000` 连、`Ctrl` + `C` 收尾，加 `-m`（`--manual`）。

## TCP 持续接入

运行 `./build/bin/multishot_echo_server`，在另外两个终端分别运行 `nc 127.0.0.1 7000` 并输入文本。服务端和普通 TCP 示例使用同一个端口，不能同时启动。Ctrl+C 取消监听，已接入的客户端断开后进程退出。

每个成功的 fd 只交给回调一次。`co_await` 返回成功表示这次请求已经结束，示例会再提交一次；取消或报错则退出。参见[接口和生命周期](../docs/architecture.md#tcp-multishot-accept)。

## UDP 回显

运行 `./build/bin/udp_echo_server`，在另一个终端执行 `nc -u 127.0.0.1 7000`，输入一行并回车。服务端按来源地址回复，空数据报也会回显。超过 2048 字节的数据报会被丢弃，服务端继续接收下一条。按 Ctrl+C 停止服务端。

固定对端的 `connect`、`send`、`recv` 用法见 [connected_round_trip](../tests/test_udp.cpp)。

## 示例与压测载体的分工

`echo_server.cpp` 和 [`bench/echo_bench.cpp`](../bench/echo_bench.cpp) 都是 TCP 回显，用途不同：

- `examples/echo_server.cpp` 求可读：固定 4 个 engine、写死端口、每步打印，适合对着源码读一遍。它不接参数，也不为压测调优。
- `bench/echo_bench.cpp` 求可控：`--engines N` 决定 engine 数，`--cpus 2,4,6` 把每个 engine 绑到一个核，没有多余打印，收尾时汇总连接数、字节数与错误数。`docs/bench.md` 里的数字全部出自它。
