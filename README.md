# llco

一个高性能、轻量级的 C++23 协程编排运行时。

## 用例

```cpp
constexpr int JOBS = 8;

task<> job(latch *done) {
    std::this_thread::sleep_for(20ms);  // stand-in for real work
    done->count_down();
}

task<> fan_out(latch *done) {
    for (int i = 0; i < JOBS; ++i)
        run(job(done));                 // idle handoff, or shared queue when busy
    co_await done->wait();              // when_all, in one line
}

int main() {
    scheduler::init(4);
    latch all{JOBS};
    sync_run(fan_out(&all));            // wait for all children; elapsed time depends on scheduling
}
```

将任务作为协程函数就可以如示例代码般编排运行。完整可跑的版本是 [examples/fanout.cpp](examples/fanout.cpp)，其余场景见 [examples/README.md](examples/README.md)。

## 快速开始

需要 Linux（io_uring）、CMake ≥ 3.25、Ninja、liburing；编译器用 clang 22 + libc++ 或 GCC 14。liburing 头文件需提供 `io_uring_prep_sendto`，UDP `send_to` 需要内核支持在 `IORING_OP_SEND` 中指定目的地址。 TCP multishot accept 需要 `io_uring_prep_multishot_accept` 和支持该操作的内核；普通 `accept()` 和 `accept_fd()` 仍可独立使用。

```bash
cmake --preset default
cmake --build --preset default
ctest --preset default
```

五套构建都在 [CMakePresets.json](CMakePresets.json) 里：`default`（clang + libc++）、`asan`（ASan + UBSan）、`tsan`（ThreadSanitizer）、`trace`（打开 trace）、`gcc`（G++ 14）。示例、测试与 bench 统一输出到 `build/bin`。

```bash
./build/bin/echo_server      # TCP：nc 127.0.0.1 7000
./build/bin/multishot_echo_server  # TCP 持续接入，和 echo_server 任选一个运行
./build/bin/udp_echo_server  # UDP：nc -u 127.0.0.1 7000
scripts/trace.sh fanout     # 生成 trace.json，可借助 ui.perfetto.dev 可视化
```

## 协程帧分配

`task<T>` 保留编译器原生分配路径。`task<T, Alloc>` 用 [FrameAllocator](include/llco/concepts/frame_allocator.hpp) 指定静态分配策略，`run` 系列创建的包装帧也使用该策略。嵌套任务各自按返回类型选择分配器。编译器可以省略帧分配。

- `Alloc::allocate(n)` 按字节分配，至少满足默认 `new` 对齐，失败抛异常。`Alloc::deallocate(p, n) noexcept` 必须支持另一线程按原地址、原字节数释放。
- 使用自定义策略时，若返回值 `T` 需要更高对齐，llco 会额外申请填充空间并保存原地址。仅凭帧大小无法推断参数和跨挂起点局部变量的对齐要求；它们需要更高对齐时，分配器须自行保证。
- `sync_run` 和 `sync_run_at` 在提交途中分配失败，会等待已接收的任务完成再抛出原异常。TaskMaker 在 engine 上执行时抛出的异常仍交给对应的 detached handler。

## 架构

```mermaid
flowchart LR
  U["task&lt;T&gt; + co_await"] -->|"run / sync_run / submit"| S["scheduler（进程单例）"]
  S -->|"idle handoff"| E["engine 0..N"]
  S -->|"未被 idle engine 接收"| Q["有界共享队列"]
  Q -->|"每轮最多领取一个"| E
  E --> L["本地队列"]
  E --> R["io_uring + eventfd（同一个阻塞点）"]
```

`submit` 从轮转起点扫描空闲 engine，未被接收的任务进入容量为 8192 的共享队列；不向忙碌 engine 的本地队列回退。engine 只接受可选队列源，不依赖 scheduler。该规则不保证严格轮转、TCP 连接均分或不饿死。分层理由与每处取舍见 [docs/architecture.md](docs/architecture.md)。

## 文档

- [docs/README.md](docs/README.md) —— 全部文档的索引
- 三篇最能说明取舍的 ADR：[0003 eventfd 作为唯一阻塞点](docs/adr/0003-eventfd-blocking-point.md)、[0007 socket 只走 send/recv（SIGPIPE 实测）](docs/adr/0007-sockets-use-send-recv.md)、[0009 IO 错误是值不是异常](docs/adr/0009-io-errors-are-values.md)
- [docs/bench.md](docs/bench.md) —— 微基准、测量方法与如何读数字
- [GLOSSARY.md](GLOSSARY.md) —— 术语表

## 性能

TCP 建连和回显分开测：[multishot accept 与 CQ 快照的裸机对照](docs/bench-accept.md)。

### 调度策略 A/B

在 Ryzen 5 PRO 6650U 上，4 个 engine、1 个提交线程运行固定随机顺序的混合负载（约 95% 的任务耗时 2 µs，5% 耗时 200 µs）。与轮转相比，空闲直投加共享队列使吞吐提高 **21.6%**，短任务从提交到首次执行的 p99 从 **4.21 ms 降至 3.30 ms**。代价出现在极短任务上：2 个 engine、2 个提交线程处理空任务时，吞吐下降 **27.0%**。[完整报告与 49 组对照](docs/bench-scheduler.md)

### 历史微基准与 TCP echo

以下数据采自引入共享队列前的版本，保留作基础路径和网络端到端对照。

运行时微基准（同机 A/B）：单次 `try_add`、跨线程唤醒、`spawn` + 完成、`sync_wait` 往返、`resume_on` 往返。方法见 [docs/bench.md](docs/bench.md)。

echo_server 对照组，裸机 Ryzen 5 PRO 6650U + NixOS 6.18，4 KB 消息、单连接 ping-pong，三次中位数：

| 实现               | 吞吐         | p50      | p99      | 服务端 CPU | 系统调用/消息 |
| ------------------ | ------------ | -------- | -------- | ---------- | ------------- |
| 手写 epoll（对照） | 46.0 k msg/s | 20.61 µs | 24.23 µs | 31.0%      | 3.00          |
| raw io_uring（对照，零框架） | 44.1 k msg/s | 21.60 µs | 25.43 µs | 40.6% | 5.00 |
| llco，1 engine     | 43.5 k msg/s | 21.66 µs | 26.96 µs | 41.1%      | 5.00          |

三层对照可得结论：**框架本身几乎 0 开销**（raw io_uring → llco 只差 0.06 µs、0.5 个百分点的 CPU，系统调用数完全相同）。单连接时开销大的是 **io_uring + eventfd 的每消息唤醒**（每消息 5 次系统调用 vs epoll 的 3 次）。

384 连接、六线程负载端、engine 各绑一核时：

| 实现                         | 吞吐          | p50     | p99     | 服务端 CPU |
| ---------------------------- | ------------- | ------- | ------- | ---------- |
| 手写 epoll（对照）           | 134.6 k msg/s | 2857 µs | 3003 µs | 63.7%      |
| raw io_uring（对照，零框架） | 147.5 k msg/s | 2599 µs | 2731 µs | 57.0%      |
| llco，1 engine               | 146.6 k msg/s | 1705 µs | 1751 µs | 58.0%      |
| llco，2 engines              | 290.6 k msg/s | 852 µs  | 884 µs  | 113.2%     |
| llco，3 engines              | 367.1 k msg/s | 977 µs  | 2000 µs | 182.9%     |

单连接时 io_uring 比 epoll 贵（每消息 5 次系统调用对 3 次），连接数上来后反过来：llco 每消息只付 0.031 次 `io_uring_enter`，一次提交带走约 32 条消息，而 epoll 每条消息固定 1 次 `recvfrom` + 1 次 `sendto`。所以这里 llco 比 epoll 快 8.9%、服务端 CPU 低 5.7 个百分点。

机器条件、归因与八条失真点见 [docs/bench.md](docs/bench.md)。

## 已知限制

- 没有子任务级取消与超时：`io::cancel` 按 fd 取消，`io::timeout` 只做定时，到期不会取消别的 op。`stop()` 要等 `running_io() == 0`，连接上待完成的 `recv` 必须先 `io::cancel` 才能退出，未完成的 timer 也让 `stop()` 等到到期。
- IPv4 only；`net::connection` 不设 `TCP_NODELAY`（示例与压测载体自己设）、没有连接数上限。
- 本地队列和共享队列容量各为 `QUEUE_CAPACITY = 8192`：`scheduler::submit` 未能直投且共享队列满时返回 `false` 并销毁帧（[ADR-0004](docs/adr/0004-full-queue-policy.md)）。
- `stop()` 先向全部 engine 请求停止，再逐个等待本地/共享队列排空和各自 `running_io() == 0`；不保证等待任意悬挂在 event 上的任务完成。
- 已启动任务不会自动迁移；捕获 ring 相关对象的任务即使尚未启动，也必须用 `submit_at` / `run_at` 提交到所属 engine。event 恢复在本地队列满时仍可回退到调用线程内联，不能据此承诺任意恢复路径的线程亲和。
- `scheduler::pending()` 只采样共享队列积压，不统计本地队列、in-flight 任务或 I/O。`submit` 的异常由 scheduler handler 管理，`submit_at` / `spawn` 使用 engine handler（[ADR-0015](docs/adr/0015-idle-handoff-and-shared-queue.md)）。
- `scheduler` 是进程内单例，`init` / `stop` 不得与 `submit` 并发。
- engine 默认不绑核：`init(count)` 不传核表时线程由内核放置，`isolcpus` 机器上会挤在一个核（[ADR-0013](docs/adr/0013-engine-affinity.md)）。
- `trace::flush` 只能在没有其它线程产生事件时调用（典型：所有 engine 停止后）。
- 不做 work stealing、优先级队列、跨进程。

## License

MIT
