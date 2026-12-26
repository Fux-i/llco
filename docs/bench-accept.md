# TCP multishot accept：接入吞吐与调度延迟

在 `edi` 的回环测试中，V2 单并发从 oneshot 切换到 multishot 后，1 个 engine 的成功回显连接数从 15,549 增至 18,199 次/s（+17.04%），3 个 engine 从 15,781 增至 16,868 次/s（+6.89%）。两组各五轮的 multishot 吞吐都更高。

并发 16、64、256 时，六组吞吐中位数变化为 −0.75% 至 +0.54%，服务端进程 CPU 时间中位数减少 10.01% 至 13.07%。这些组都集中在约 2.6 万次/s；未单独排除负载端瓶颈，不能据此推断内核 accept 的上限。

[原始 JSONL](bench-accept-results.jsonl) 共 200 行，40 组各 5 次。[驱动](../scripts/bench_accept.py)按轮次交错版本。正式窗口共验证 3,784,826 次短连接回显，所有运行的客户端、预热和服务端错误计数均为 0。短连接每行的 `accepted` 都等于 `warm_ok + ok`。

## 吞吐

每列为五轮中位数，变化按两列中位数的比值计算。胜次按同一轮 V2 的两种模式配对，严格大于才算胜，和中位数比较可能不同向。

短连接（成功回显连接数/s）：

| engine | 并发 | V0 | V1 | V2-one | V2-multi | multi 对 one | multi 胜次 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 1 | 15531 | 15549 | 15549 | 18199 | 17.04% | 5/5 |
| 1 | 16 | 25997 | 25946 | 25999 | 25849 | -0.58% | 1/5 |
| 1 | 64 | 26240 | 26142 | 26240 | 26240 | 0.00% | 2/5 |
| 1 | 256 | 26354 | 26368 | 26374 | 26176 | -0.75% | 4/5 |
| 3 | 1 | 15789 | 15605 | 15781 | 16868 | 6.89% | 5/5 |
| 3 | 16 | 25990 | 25946 | 26013 | 26064 | 0.20% | 4/5 |
| 3 | 64 | 26239 | 26173 | 26111 | 26252 | 0.54% | 5/5 |
| 3 | 256 | 26184 | 26112 | 26176 | 26298 | 0.47% | 4/5 |

长连接（消息/s）：

| engine | 连接 | V0 | V1 | V2-one | V2-multi | multi 对 one | multi 胜次 |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 384 | 157162.9 | 157814.3 | 157024 | 157865 | 0.54% | 2/5 |
| 3 | 384 | 220553.4 | 221284.5 | 221183.3 | 219301.2 | -0.85% | 2/5 |

长连接计时前已经完成建连。对比 V0 和 V2-one，1 个 engine 为 −0.09%，3 个为 +0.29%。快照单独引入后（V1 对 V0），八组短连接的变化在 −1.17% 到 +0.12% 之间。没有测持续补充 CQ、但不经过 TCP 回显的独立负载。

## V2 短连接的延迟与开销

每格为 oneshot / multishot。CPU 单位为秒，其余为微秒。p99 为各轮 p99 的中位数，原始行还保留回显 p50、p99.9 及探针样本数。

| engine | 并发 | 首次回显 p99 | 进程 CPU | 探针 p99 | 取消 | 关停总计 |
|---:|---:|---:|---:|---:|---:|---:|
| 1 | 1 | 57.61 / 51.06 | 0.4557 / 0.4640 | 11.76 / 14.30 | 21.48 / 21.55 | 111.89 / 109.82 |
| 1 | 16 | 482.16 / 483.52 | 0.5700 / 0.5130 | 17.81 / 18.50 | 21.95 / 37.40 | 112.15 / 131.45 |
| 1 | 64 | 1908.80 / 1909.17 | 0.5674 / 0.4932 | 18.11 / 18.02 | 21.52 / 22.17 | 132.19 / 112.16 |
| 1 | 256 | 9207.83 / 9294.14 | 0.5632 / 0.4899 | 17.45 / 17.53 | 22.01 / 22.37 | 111.81 / 131.72 |
| 3 | 1 | 54.63 / 53.39 | 0.5011 / 0.4670 | 13.49 / 9.63 | 21.58 / 37.89 | 105.26 / 121.39 |
| 3 | 16 | 483.76 / 481.08 | 0.7778 / 0.6870 | 9.82 / 9.71 | 33.34 / 37.67 | 141.73 / 121.55 |
| 3 | 64 | 1934.87 / 1920.22 | 0.8087 / 0.7238 | 12.30 / 13.79 | 37.94 / 38.12 | 132.10 / 146.51 |
| 3 | 256 | 9313.50 / 9277.22 | 0.8152 / 0.7180 | 12.37 / 13.97 | 23.25 / 37.88 | 207.22 / 156.59 |

探针延迟有升有降。例如 3 个 engine、并发 256 时从 12.37 µs 增至 13.97 µs。CQ 快照限制单轮消费的事件数，不限制回调耗时，不能保证任务延迟上限。这次没有在旧版无限排空策略上运行 multishot，不能量化快照对 multishot 的独立提升。

## 为什么要处理成功终止

首次试跑中，1 个 engine、256 并发的 multishot 服务端只提交一次 accept，请求在交付 187 个 fd 后成功结束，随后客户端超时。该试跑不计入正式结果。改为调用者在成功结束后重挂，收到错误或停止标志则退出。正式矩阵内，256 并发的 10 次 multishot 运行共重挂 24 次，每次 1–4 次，其他配置均为 0。计数包含预热；没有直接测量内核终止原因。

库保持[单次请求契约](architecture.md#tcp-multishot-accept)：最后一条 CQE 即使没有 `F_MORE`，仍可能携带需要交付的 fd。重挂时无需再次处理这个 fd。

## 实验条件

- NixOS 裸机 `edi`，Ryzen 5 PRO 6650U，Linux 6.18.43，Clang 22.1.8 + libc++，`-O3 -DNDEBUG`。使用项目锁定的 Nix 环境和 atomic_queue `40624b8`。只把当前会话的 fd 软上限从 1024 调到 8192。
- 三份运行时头文件，使用同一份[服务端](../bench/accept_bench.cpp)编译。V0 `682469a` 为基线，V1 `3ece7e8` 只改 CQ 快照，V2 `55db518` 加入持续分发。V2 的两种接入方式共用一个可执行文件。V1 对 V0 看快照；V2-one 对 V1 看普通路径变化；V2-multi 对 V2-one 看接入模式差异。
- 同机 IPv4 回环。1 个 engine 绑 CPU 2，3 个绑 2/4/6。短连接客户端绑 8，探针线程绑 10；长连接客户端用 8 和 10。每轮打乱场景和版本顺序，种子 20261226。每组 5 次，每次启动新服务端。
- [短连接](../bench/accept_load.cpp)：单线程非阻塞 epoll，维持 1/16/64/256 个并发槽位。每条连接核对一次 64 B 回显后用 `SO_LINGER={1,0}` 关闭，避免 TIME_WAIT 挤占临时端口；对端收到的预期 `ECONNRESET` 不计入服务端错误。预热 150 ms，另起客户端测 1 s，截止后不再建连，最多再给已发起的请求 250 ms。`cps` 按窗口内发起且最终成功的连接数计算。首次回显延迟从调用 connect 前到读满 64 B，分位数按成功样本的最近秩计算。
- [长连接](../bench/echo_load.cpp)：384 条连接、每条最多 1 条在途消息，4096 B。独立客户端预热 1 s，另起客户端建立连接后测 1 s，`rps` 只统计消息，不含建连。两轮客户端各建 384 条连接。
- `accepted`、`rearmed` 和 `server_errors` 覆盖服务端整个生命周期，含预热。`cpu_s` 是测量客户端启动至退出期间的服务端进程 CPU 秒，含探针和客户端收尾时段，不是单个 accept 的 CPU 成本。
- 短连接期间主线程每次 poll 超时 1 ms 后用 `sync_run_at(0, ...)` 插入一个探针，记录创建任务前到它开始执行的时间；不含回程。长连接不开探针。`cancel_us` 从负载退出后发起取消到取消和原请求都已结束，`stop_us` 从同一起点到 scheduler 停止，均不代表满载关停延迟。持续建连下的取消另有[正确性测试](../tests/test_tcp_placement.cpp)。
- 短连接是闭环负载，包含握手、回显、客户端和调度开销。单线程客户端可能限制吞吐；没有单独测纯 accept 上限，也没有采集硬件计数器。一次窗口只有 1 s，五轮中位数不能证明小幅差异可复现到其他机器。

## 复现

在 `edi` 的仓库根目录运行。需要能读取三个提交，`build/_deps/atomic_queue-src` 是 CMake 已下载的 atomic_queue。远端实测用独立目录，未改原 checkout、系统 sysctl 或电源策略。

```bash
nix develop --offline
set -eo pipefail
ulimit -Sn 8192
work=$(mktemp -d)
for spec in v0:682469a v1:3ece7e8 v2:55db518; do
    v=${spec%:*}
    mkdir "$work/$v"
    git archive "${spec#*:}" include | tar -C "$work/$v" -xf -
    clang++ -O3 -DNDEBUG -std=c++23 -stdlib=libc++ -pthread \
        -Ibuild/_deps/atomic_queue-src/include -I"$work/$v/include" \
        bench/accept_bench.cpp -luring -o "$work/$v/server"
done
for client in accept_load echo_load; do
    clang++ -O3 -DNDEBUG -std=c++23 -stdlib=libc++ -pthread \
        "bench/$client.cpp" -o "$work/$client"
done
driver=$PWD/scripts/bench_accept.py
cd "$work"
python3 "$driver" --quick
python3 "$driver" > results.jsonl
```

按 `(kind, engines, conns, variant)` 分组，每个字段取五轮中位数。下列命令复算两种 V2 接入方式的吞吐差异：

```bash
python3 - <<'PY'
import json, statistics
from collections import defaultdict
samples = defaultdict(list)
for line in open("results.jsonl"):
    row = json.loads(line)
    key = row["kind"], row["engines"], row["conns"]
    samples[key, row["variant"]].append(row.get("cps", row.get("rps")))
for key in sorted({key for key, _ in samples}):
    a, b = (statistics.median(samples[key, v]) for v in ("v2-one", "v2-multi"))
    print(key, a, b, f"{b / a - 1:+.2%}")
PY
```
