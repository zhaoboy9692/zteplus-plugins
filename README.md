# ZTEPlus 原生插件合集 (`rpkg-v1`)

面向 **ZTEPlus**（中兴原厂固件无损增强面板）的两个轻量级 Go 原生插件，编译为静态 ARM64 单文件，零脚本依赖、低内存占用（约 5~6 MB），自带现代 Web 控制面板并自动挂载到 ZTEPlus 左侧菜单。

## 插件列表

### 1. `static-ip-guard` — 自动固定 IP 管理
* **自动巡检绑定**：后台定时扫描中兴 `DHCPSHostInfo`，自动把新接入的设备 MAC ↔ IP 写入中兴原厂 `DHCP4sStaticAddr` 静态绑定表并持久化保存。
* **可视化管理**：实时查看在线设备与已固定列表，支持一键同步全部设备、手动添加/解绑，支持调整巡检间隔、最大绑定上限与 DHCP 默认租约时间。
* **适用架构**：Linux ARM64（如中兴巡天 BE3600 Pro / BE5100 / BE7200 等）。

### 2. `pppoe-redial` — PPPoE 一键重拨与定时换 IP
* **一键安全重拨**：点击按钮触发 `pppd` 干净重拨，支持自定义等待秒数，实时对比前后 PPPoE IP 与外网出口 IP。
* **定时自动换 IP**：支持**每天固定时间**（如 `04:00`）或**每隔 N 小时**自动重拨换 IP。
* **历史记录**：持久化保存最近 30 次重拨换 IP 记录，随时可查可清。

## 安装方式

1. 前往本仓库 [Releases](https://github.com/zhaoboy9692/zteplus-plugins/releases) 下载对应插件的 `.rpkg` 安装包：
   * `static-ip-guard-1.0.0-arm64.rpkg`
   * `pppoe-redial-1.0.0-arm64.rpkg`
2. 打开中兴路由器 **ZTEPlus 面板**（默认 `http://192.168.5.1:9099`）→ **插件管理** → 选择本地 `.rpkg` 包上传安装即可（需确保插件配置允许未签名本地包）。

## 从源码编译打包

依赖：Go 1.22+、`xz`、`python3`、`tar`。

```bash
./scripts/build.sh
```

编译完成后，会在 `dist/` 目录生成两个可直接安装的 `.rpkg` 包及 `SHA256SUMS.txt`。
