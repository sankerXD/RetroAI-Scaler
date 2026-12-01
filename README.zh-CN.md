<div align="center">

# RetroAI-Scaler

</div>

---

<div align="center">

<img src="pictures/icon.png" width="200" alt="RetroAI-Scaler">

**安卓掌机上的 RetroArch 实时 AI 画面增强**

[English](README.md) · [简体中文](README.zh-CN.md)

</div>

老游戏是照着小屏幕画的。到了现代掌机上被拉到 1280×960，就糊了。

RetroAI-Scaler 直接拿 RetroArch 的原始画面，通过AI渲染之后重新铺回到屏幕上。

![未处理、HD-2D 与 ESPCN 对比](pictures/comparison.png)

## 界面

![主界面与悬浮菜单](pictures/ui.zh.png)

主界面负责设置和启停。悬浮菜单负责调画面，游玩时它就浮在 RetroArch 上面，
调什么下一帧就变，不用重启。

## 软件功能

### AI 引擎

| 引擎 | 适合 | 代价 |
| --- | --- | --- |
| **像素边缘重建** | 2D 像素画：GBA、GBC、FC、SFC、MD | 免费 |
| **HD-2D 光影** | 想让 2D 像素画看着"现代"一点 | +1 帧 |
| **ESPCN Fast / HQ** | PS1、3D、有渐变和抖动的画面 | +1 帧 |
| **ESPCN Ultra** | 旗舰掌机再考虑 | +1 帧 |
| **GPU 锐化** | 更硬朗的原始观感 | 免费 |

像素边缘重建认得出"这串阶梯本来是条斜线"，把它重画成斜线，平坦的地方和单像素的细节
一概不动。不吃算力，像素画用它就对了。

HD-2D 一个像素都不改，只是估出深度给画面打光，平平的 2D 场景会变得像个立体小舞台。

ESPCN 是跑神经网络重建。倍率 1× 到 6×，选成跟屏幕实际放大的倍率一样就行，菜单里
写着是多少。

### 多大都锐

画面永远按整数倍放大，一个游戏像素占整数个屏幕像素，边缘不会被抹开。这个不用管，
自动算。

### CRT 质感

两条滑杆：**扫描线强度**和**遮罩强度**，默认都关着。想开多大开多大，画面不会因此
变暗发闷，纯看口味。

### 可选遮罩

遮罩就是画面前面那块玻璃的纹理。在悬浮菜单的**遮罩类型**里挑一种，再用遮罩强度
调深浅。

| 遮罩 | 长什么样 | 适合 |
| --- | --- | --- |
| **关闭** | 什么都没有 | 干净、现代 |
| **光栅** | 细竖条纹，特丽珑那味 | 大多数机种 |
| **荫罩** | 交错的点阵，老显像管 | FC、SFC、MD |
| **狭缝** | 更粗的砖块状缝隙 | PS1、街机 |
| **GB 液晶** | 粗大的绿色点阵，像素还带一点投影 | GB |
| **GBC 液晶** | 细一些的彩色格子，没背光那种发白感 | GBC、GBA |

### 每个机种分开记

引擎、倍率、遮罩、每条滑杆都按机种单独存。GB 换 PS1 再换回来，不用重调。

## 运行要求

- Android 11 以上，arm64
- 装了 **RetroArch**
- 前端用**天马G（Pegasus）**，游戏从它启动
- 掌机性能 Helio G90T 起步，ESPCN Ultra 要旗舰 GPU

## 上手

**1. 装好、授权**

安装 APK 打开，把它列的三个权限给了：悬浮窗、使用情况访问、所有文件访问。缺哪个
界面上会写。

**2. 初始化，只做一次**

打开【初始化设置】卡片，按上面两个按钮依次来：

- **1 · 设置核心**：照提示在 RetroArch 里走一遍 *加载核心 → 安装或还原核心*，选它
  指名的那个文件；然后再进*加载核心*，选中结尾带 **(RetroAI)** 的那项。
- **2 · 覆盖天马G配置**：点一下就好，启动项会指到新核心上。

做完卡片上会写有多少个机种设置好了。想还原点【撤销】，启动项和 APP 改过的 RetroArch
配置都会还回去。

**3. 玩**

完成设置之后启动 AI 增强引擎，它会在后台一直工作，不需要关闭，换机种会自动配置。

> 万一卡住了，`adb shell am force-stop com.retroai.scaler` 能清掉，重启设备也行。
> 服务不会自己启动。

## 有些机种要走录屏

少数核心的画面是 GPU 画的（DC 的 Flycast、硬件渲染的 PS1 和土星核心），从模拟器
内部读不到东西，APP 会改成让你开**录屏模式**，遇到了它会主动提示。

还有几个平台是真帮不上忙：DC、PSP、NGC、Wii、NDS、3DS 分辨率太大，一块屏幕上塞不下
增强后的画面。这种情况 APP 会直说并停下，不会给你留个坏掉的画面。

## 设置

**语言**跟随系统，也可以自己指定。**检查版本更新**去 GitHub 问一下有没有新版，有就
用浏览器打开发布页。不会背着你下载或安装东西。

## 构建

```bash
./setup_toolchain.sh          # Android SDK / NDK / CMake / ncnn
./gradlew assembleDebug
```

## 实现说明

[AGENT.md](AGENT.md) 是这个项目的工程记录，写了每处为什么这么做，以及换个做法会
出什么问题。模型和训练在 [RetroAI-Model](https://github.com/sankerXD/RetroAI-Model)。

## 致谢

- [ncnn](https://github.com/Tencent/ncnn) —— Tencent，BSD 3-Clause
- CRT 遮罩几何参考 Timothy Lottes 的公有领域实现
- Scale2x / AdvMAME2x 边缘规则由 Andrea Mazzoleni 提出
- 反射式液晶面板：照明模型参考 hunterk 的 `frontlit-reflective`（公有领域），
  单元几何取自 fishku 的 `authentic_gbc`（CC0），GBC 色彩矩阵来自 Pokefan531 与
  hunterk（公有领域），均出自
  [libretro/slang-shaders](https://github.com/libretro/slang-shaders)

## 许可证

[GNU General Public License v3.0](LICENSE)

转接核心是运行时 `dlopen` 加载 RetroArch 的核心，不复制它的任何代码。本项目自身以
GPL 发布，由它构建出的二进制都要随附源码。

所有应用代码与 ESPCN 模型均保留在 GPL-3.0 协议下；随包附带的 `retrodepth_base`
深度权重（`app/src/main/assets/models/retrodepth_base.param` 与 `.bin`）由
`Depth-Anything-V2-Large` 蒸馏而来，遵循 **CC-BY-NC-4.0** 协议（仅限非商业用途）。
