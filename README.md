# sms_tool（arickxuan fork）

基于 [obsy/sms_tool](https://github.com/obsy/sms_tool) 的短信工具与监控扩展，目标设备为 OpenWrt `ramips/mt7621`（`mipsel_24kc`，musl）。

## 目录

| 路径 | 说明 |
|---|---|
| `smsmo/` | C 版本单二进制。保留 `sms_tool` 的 `send/recv/delete/status/ussd/at` 子命令，新增 `monitor`；libcurl 投递 webhook，支持分段短信合并、失败重试、单实例锁。 |
| `sms_tool_contrib/examples/` | 通用 shell 版监控示例，使用 `sms_tool -j` 的 JSON 输出，凭证全部外置，适合贡献给上游 `examples/`。 |
| `sms_monitor.sh` | 实际部署在路由器上的 shell 版（凭证从 `/etc/sms_monitor.conf` 读取）。 |
| `sms_monitor.conf.example` | 配置模板。**不要把填好真实凭证的 `sms_monitor.conf` 提交到仓库。** |

## 自动构建

GitHub Actions 工作流 `.github/workflows/build-smsmo.yml` 会：

1. 下载 OpenWrt 24.10.7 `ramips/mt7621` SDK（约 200MB，带缓存）；
2. 在 SDK 中编译 `curl` 包，得到 `libcurl` 头文件与库；
3. 交叉编译并 strip 出 `smsmo`；
4. 上传为 Actions artifact；推送 `v*` tag 时同时发布 Release。

手动触发：Actions 页面选择 **Build smsmo (OpenWrt mipsel_24kc)** → Run workflow。

本地构建（需在 Linux x86_64 环境，macOS 不能直接运行 SDK 的 Linux ELF）：

```sh
cd smsmo
./build-openwrt.sh
```

## 部署

```sh
scp smsmo/smsmo root@192.168.1.1:/usr/bin/smsmo
scp smsmo/smsmo.conf.example root@192.168.1.1:/etc/smsmo.conf   # 按实际修改后 chmod 600
scp smsmo/files/smsmo.init root@192.168.1.1:/etc/init.d/smsmo
ssh root@192.168.1.1 '/etc/init.d/smsmo enable && /etc/init.d/smsmo start'
```

## 安全提醒

飞书 App Secret 与 Webhook 一旦明文出现过，建议在飞书后台轮换；仓库只保留 `*.example` 模板。

## 许可证

`smsmo` 衍生自 `obsy/sms_tool`（Apache-2.0），见 `smsmo/LICENSE-2.0.txt`。
