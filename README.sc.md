<h1><img src="./assets/app-icon.png" alt="Frame Mic Tuner 防御龙版图标" width="120" align="absmiddle"> Frame Mic Tuner 防御龙版</h1>

这是 Steam Frame 上的一块 SteamVR 仪表盘面板。戴着头显时，可以用它切换头显麦克风的回声消除和降噪。用耳机时关掉回声消除，口部杂音这类细小声音也能清楚地收进来；用 Frame 扬声器时再打开，避免扬声器的声音窜进麦克风。内置的收音测试会录下应用实际听到的几秒钟，方便当场对比设置。

[English](README.md)

| 简单模式（预设） | 高级模式 |
|---|---|
| ![简单模式标签页](docs/panel-sc-quick.png) | ![高级模式标签页](docs/panel-sc-fine.png) |

## 它能做什么

- **按声音输出分别记住设置**：面板会为每个音频输出单独记住 Frame 麦克风的设置（回声消除及其自动增益、用哪种降噪及其强度）：Frame 扬声器、USB-C 耳机或转接器、蓝牙耳机。输出一变（例如插上耳机并成为当前输出），即使面板关着，应用也会自己换上该输出保存的设置，并显示「已应用 %s 的设置」，同时给出 **撤销**。没见过的输出如果是 Frame 扬声器，就从 **Frame 扬声器** 预设开始，否则从 **耳机** 预设开始。
- **声音输出和麦克风**：上方的 **声音输出** 列出已连接的输出和以前用过的输出。选择设备可查看和修改设置。**设为默认** 会切换默认输出，**清除设置** 会删除未连接设备的设置。可用摇杆或拖动滚动列表。**麦克风** 用来选择应用使用的麦克风。回声消除和降噪仅适用于 Frame 内置麦克风，使用外接麦克风时可按 **切回内置麦克风**。
- **防止开头漏播**（在声音输出列表里）：有些 USB-C 耳机转接器（用 AB13X 确认过）在无声约 1 秒后会自己关闭功放，下一段声音的开头就听不到了。打开后，应用运行期间会持续向该输出播放听不见的 5 Hz 声音，让转接器的功放不会关闭。AB13X 转接器默认打开，其他输出默认关闭；安静时可能听到轻微的沙沙声，也会多耗一点电。
- **简单模式和高级模式**。**简单模式** 提供耳机和 Frame 扬声器预设。**高级模式** 可设置回声消除和自动增益，并在降噪下拉菜单中选择 **关**、**系统RNN**、**FFT-Legacy**、**FFT-v2**、**FFT-Experimental** 或 **XiphRNN**。面板会打开上次使用的标签页。
- **收音流程**：显示是否有应用正在使用麦克风，以及声音实际经过哪些处理（麦克风 → 音质调整 → 回声消除 → 降噪 → 应用），数据来自当前的 PipeWire 连接。**自动增益** 在回声消除内部运行，所以挂在回声消除这一格的下方；在高级模式里，开关下方有一行说明它只在回声消除开启时工作。
- **静音**：标题栏显示「使用中」「未使用」或红色的「静音中」（从 Steam、`wpctl`、aux 按钮或其他地方静音都一样），旁边就是 **静音** / **取消静音**。
- **收音测试**：最多录 10 秒应用最终收到的声音，在面板里保留最近 5 条，并用当前输出播放。每条录音可以手动导出 WAV。
- **更新**（右上角按钮）：显示当前版本，可立即检查和安装本仓库的更新，也可关闭自动检查。粉色圆点表示有更新或更新结果。
- 界面支持英语和简体中文。文字和控件满足 WCAG 2.x AA 对比度。

为什么需要它：应用使用麦克风时，SteamOS 会让声音经过音质调整、回声消除和降噪。回声消除会大幅削弱细小声音，降噪会把不像人声的声音变成无声。用耳机时没有需要消除的扬声器声音，关掉回声消除能让更多说话声通过。RNN 降噪还可能滤掉呼吸声和耳语（在 Frame 上实测，即使调到最弱，呼吸声也降低了 10–55 dB）；**FFT-Legacy** 只降低一直在响的背景声（默认强度下约 20 dB），呼吸声和耳语基本保留（只降低 0–1.4 dB）。SteamOS 的回声消除里还内置了自动增益控制，用 Frame 扬声器时传给应用的声音比用耳机时更响（用正常音量说话时实测约 6 dB，具体随说话音量而变），所以在 VRChat 等应用里每换一次输出就要调一次麦克风音量；关掉 **自动增益**，就能在 Frame 扬声器上保留回声消除，同时声音大小和用耳机时基本一致。

## 需要准备

- 一台打开了开发者模式并能 SSH 登录的 Steam Frame（设置 > 系统 > 开发者模式，然后在开发者项里设置密码）。请用不易猜到的密码：打开 SSH 后，同一网络里知道密码的人都能登录头显。
- 头显上的 SteamVR。从源码构建（见下文）需要 cmake、ninja、g++、pkg-config，以及 cairo、FreeType、Fontconfig、PipeWire 和 Vulkan 的开发文件，SteamOS 里已经带了。下载的发行版一个都不需要。

## 手动安装

如果已安装上游 Frame Mic Tuner，请用原安装账户及 XDG 目录设置，在上游发布包或源码目录运行 `./install.sh --uninstall`。卸载后重启头显，再安装防御龙版 Mic（Dragon Mic）。[上游卸载说明](https://github.com/sasaken1102r/frame-mic-tuner#install-from-a-pc)

### 从发布包安装

从 [本项目的发布页](https://github.com/swarmframe/frame-mic-tuner/releases) 下载 `frame-mic-tuner-<version>.tar.gz`。在电脑的终端切换到下载目录，设置头显 IP 和版本，再把文件复制到头显：

```sh
frame_ip='头显的 IP 地址'
version='x.y.z'
scp "frame-mic-tuner-$version.tar.gz" "steamos@$frame_ip:"
ssh "steamos@$frame_ip"
```

在头显上执行。将 `x.y.z` 换成刚才下载的版本：

```sh
version='x.y.z'
tar -xzf "frame-mic-tuner-$version.tar.gz"
cd frame-mic-tuner
./install.sh
```

### 从源码安装

在头显的终端或 SSH 会话中运行：

```sh
git clone https://github.com/swarmframe/frame-mic-tuner.git
cd frame-mic-tuner
./install.sh
```

安装后重启头显一次，让 WirePlumber 加载配置。安装只写入当前用户的主目录，无需 sudo。

手动更新时，用新发布包再次运行 `./install.sh`。从源码安装的用户可在本仓库的源码目录运行 `git pull --ff-only origin main && ./install.sh`。防御龙版 Mic 面板右上角的 **更新** 会使用本项目的 GitHub Releases。

安装内容：

- 应用本体、仪表盘 **＋**（启动程序）列表里的一项，以及图标
- 一个随 SteamVR 一起启动的 systemd 用户单元（你打开之前不会启用；见下文）
- WirePlumber 脚本和配置（`contrib/wireplumber/`），用来替换 SteamOS 的麦克风跟踪，使回声消除（及其自动增益）和降噪可以切换。除此之外的行为与原来相同。
- 更新脚本（`~/.local/share/frame-mic-tuner/frame-update.sh`，来自 `vendor/frame-updater/`），供 **更新** 使用
- LADSPA 插件安装在 `~/.local/lib/frame-mic-tuner/`。systemd 用户服务 `frame-mic-tuner-denoise.service` 在独立的 PipeWire 进程中加载插件和无自动增益的回声消除。新旧算法只在切换期间并行处理。

## 手动卸载

卸载默认执行完整清理，无需加 `--purge`。卸载成功后，安装、更新和运行产生的应用专属文件与状态都应清除，包括旧版本留下的专属数据。重新安装时从初始应用设置开始。

在头显上执行已安装的卸载命令：

```sh
~/.local/bin/frame-mic-tuner-uninstall
```

也可在解压后的发布包或本仓库源码目录里执行 `./uninstall.py` 或 `./install.sh --uninstall`。请用安装时的账户运行，无需 sudo。

脚本先停止面板、滤波和更新进程，再删除服务、自启、启动器、程序、配置、运行时文件、更新日志和应用专用缓存。卸载会重启 PipeWire、WirePlumber 和此前运行的 PulseAudio 兼容服务。SteamOS 当前的默认输入与输出选择会保留。脚本移除 WirePlumber 中的应用专属条目，恢复 Valve 原生麦克风策略，并等待默认输入和输出设备就绪。如果当前 SteamOS 仍提供 RNN 降噪控件，脚本会写回安装时读到的人声门槛和延长收音设置。游戏或串流的声音可能短暂断开。

重载期间会暂时停止 PulseAudio 的监听 socket 和兼容服务，防止后台客户端提前拉起服务。PipeWire 和 WirePlumber 恢复后，再按卸载前记录的状态恢复 PulseAudio。重载出错或中断时，卸载器会尝试启动系统音频，并保留恢复记录供重试。

静音只恢复本程序实际改动过的麦克风。有设备时可直接恢复，外接设备离线时则核对 WirePlumber 保存的对应输入路由或节点，确认静音仍是本程序最后写的值后才改回去。找不到匹配记录时，脚本会打印设备名并完成卸载。核验通过后才删除已安装的卸载器、恢复记录和发行包清单内的解压文件。

更新文件和应用缓存默认在 `~/.cache/frame-mic-tuner/`，卸载会删除它们。系统按自己的规则保留共享日志和崩溃转储。源码、手工构建产物、下载的压缩包和主动导出的文件会保留。

## 用法

1. 打开 SteamVR 仪表盘，按 **＋**（启动程序），选择 **防御龙版 Mic**（英文为 **Dragon Mic**）。选中仪表盘底部的防御龙图标，打开面板。已经在运行时再启动一次，只会打开面板。
2. **声音输出** 按钮显示你正在收听的输出。在 **简单模式** 的「<输出> 的预设」下，选择 **耳机** 或 **Frame 扬声器**。这是预设：它们把回声消除和降噪设成建议值（每张卡片上的标签会写出来）；已保存的降噪参数会保留。应用会记住该输出的选择，下次回到这个输出时会自动切换。想细调就换到 **高级模式**。如果这时的设置和两个预设都不一样，简单模式会显示「正在使用自定义设置」。
   - **关** 跳过降噪。**系统RNN** 使用 SteamOS 的人声降噪。**FFT-Legacy** 保留原算法和已有设置。**FFT-v2** 更快跟踪底噪变化，并保护持续发声和轻声起音。**FFT-Experimental** 是试用滤镜，加强了风扇降噪，但可能吞掉耳语开头或压低低沉人声。原先选择 FFT-v3 的用户会沿用这个选项，可随时切回 **FFT-v2**。**XiphRNN** 使用独立的 Xiph RNNoise 模型，没有额外的人声门限。
   - 选 **系统RNN** 时，拖动 **人声门槛** 和 **延长收音** 来调节。SteamOS 的默认是 23% 和 500 毫秒；**恢复默认** 可以改回去。降噪关闭时它们显示为灰色，不起作用。
   - **FFT-Legacy**、**FFT-v2** 和 **FFT-Experimental** 按输出共用 **降噪强度**（0–40 dB，默认 20 dB）。FFT-v2 会对确认的低频底噪自动加深衰减。更高的设置也会提高难以辨认的背景声的基础衰减。升级后重启一次头显，即可加载新模式。
   - 游戏和试音持续使用内置麦时也能切换降噪。新算法预热时，旧算法继续处理音频。FFT 和 XiphRNN 在共享滤镜里交叉淡化。切入或切出**系统RNN** 时，应用会先验证新路径能持续传送音频，再切换内置麦克风的上游。系统 RNN 使用 SteamOS 原生节点，关闭自动增益时仍使用应用独立的回声消除。选择**关**时，运行中的内置麦链路仍让一个降噪算法处理音频作为待命，重新开启时直接用它接手。新算法不可用时，继续使用健康的降噪算法。
   - **自动增益**（在回声消除旁边）是 SteamOS 回声消除里的自动增益控制。SteamOS 默认开启。简单模式的两个预设都会保留当前输出保存的自动增益设置。关闭后，应用会改用它自己的同一个回声消除，只是关闭了自动增益控制，这样它不会自己把你的声音调大。它只存在于回声消除之内，所以回声消除关闭时它是灰色的。刚安装后，在重启一次头显之前它是灰色的。
   - FFT 模式都尽量保留呼吸声和耳语。默认强度下，**FFT-Legacy** 可能压低长音，风扇升档后也需要几秒才能跟上。
   - SteamOS 的音频每次重新启动（例如重启之后）都会把人声门槛和延长收音恢复成默认；降噪强度也会在它的服务重新启动时回到 20 dB。应用按输出保存你的值，并在启动时和输出变化时再设上去，所以只在应用运行期间有效。如果希望一直有效，请打开 **随 SteamVR 启动**。应用没在运行时，用的是 SteamOS 的默认值。
   - 应用自己切换之后，简单模式会显示「已应用 <输出> 的设置」。**撤销** 会恢复切换前的设置，并把那个值重新记成这个输出的设置。
3. **声音输出**（左上）：打开「选择声音输出」。按一行即可查看该输出的设置（现在没连接的输出也可以改；下次它成为输出时会用上）。**设为默认** 与 SteamVR 的音频设置一样，把该输出设为默认。**清除设置** 会删除未连接输出里记住的设置。**防止开头漏播**（除 Frame 扬声器以外的每一行）用来切换是否向该输出播放听不见的声音。用摇杆或拖动来滚动。
4. **麦克风**（声音输出旁边）：**使用此麦克风** 选择应用录音用的麦克风。只要不是 Frame 内置麦克风，回声消除和降噪就不会生效，设置卡片会提供 **切回内置麦克风**。
5. **静音** / **取消静音**（上方，状态旁边）：立刻静音或取消默认麦克风的静音，不再确认。
6. **收音测试**：按 **录音**，说几句，再按 **停止**（10 秒后会自己停）。换一个设置再录一次，用每一行的 ▶ 对比。按该行的 **导出** 将样本保存为 WAV。关掉面板，录音会马上停止。
7. **随 SteamVR 启动**（底部一行）：打开后，以后会随 SteamVR 自动启动。也可以用 `./install.sh --autostart` 启用。
8. **语言**：Steam 使用中文时，面板默认用简体中文，其余情况下用英语。可在左下角切换语言。
9. **退出**：按两次，或者把指针放在仪表盘的防御龙图标上选择关闭。
10. **更新**（右上；**麦克风设置** 返回）。**本应用** 显示正在运行的版本。**立即检查** 会马上查找更新（**检查新版本** 关掉时也能用）。
    - 有新版本时，方框会出现强调色边框，并写着「有新版本 X」。按 **更新**，它会问「要更新到 X 吗？」，并给出 **取消** 和 **更新**（3 秒后问题会自己消失）。再按一次 **更新** 开始。方框随后显示进度（「更新中：正在下载」等）。
    - 安装过程中面板保持打开，继续运行旧版本。出现「已安装 X。重启应用后生效」后，按两次 **退出**，再从 **＋** 重新启动（重启 SteamVR 也一样）。如果那条提示还在，用 **关闭** 去掉。新版本如果改了 WirePlumber 脚本，也要重启头显（方框会提醒，更新日志会写明有没有改）。
    - 如果显示「这个版本不能从这里安装」（发布里没有 `SHA256SUMS` 或没有安装包），请按「手动安装」一节手动更新；方框会给出发布页。
    - 更新失败时，方框变成红框，说明原因，并写明没有改动任何东西，同时提供 **重试** 和 **关闭**。如果只是检查失败（例如没有网络），只有文字变红，**立即检查** 仍然可以按。
    - **检查新版本** 开 / 关：关掉后，自动检查停止（见「隐私」）。

也可以用 SSH 改设置：

```sh
wpctl settings --save frame-mic.echo-cancel false        # 耳机：关闭回声消除
wpctl settings --save frame-mic.echo-cancel true         # 扬声器：打开回声消除（默认）
wpctl settings frame-mic.noise-mode 6                   # 选择 FFT-Experimental
wpctl settings --save frame-mic.noise-mode               # 保存当前模式
wpctl settings --save frame-mic.auto-gain false          # 关闭回声消除的自动增益控制（默认：开）
wpctl settings --save frame-mic.keep-warm false          # 两个应用之间允许内置麦克风休眠（预热默认开启）
~/.local/bin/frame-mic-tuner --print                     # 当前值、麦克风是否在用、收音流程、输出及其保存的设置
```

降噪模式取值为 `1` 关、`2` 系统RNN、`3` FFT-Legacy、`4` FFT-v2、`5` XiphRNN、`6` FFT-Experimental。取值 `0` 会读取旧版的 `frame-mic.noise-suppression` 和 `frame-mic.steady-noise`，两者都打开时使用 FFT-Legacy。

这样改的值（或用 aux 按钮改的）会在面板打开时被注意到，最晚在输出变化时注意到，并记成当前输出的设置。

滤镜服务用一条常驻流保持内置麦克风的处理链工作，选择外置麦克风时也会继续预热。外置麦克风直接采集。试音、本机游戏和 Steam 串流可以接入同一个已预热的内置麦克风。关闭预热或停止滤镜服务会释放预热流。即使游戏没有在接收麦克风数据，常开采集和降噪也会耗电。PCVR 按键通话要避免起手等待，需要串流和游戏保持收音连接，让按键控制语音发送。主机或游戏在按键之后才打开录音设备时，仍有它自己的建流时间。

音频服务就绪后，滤镜服务在后台预热麦克风，SteamVR 按系统自己的顺序启动。预热完成后，游戏开关麦克风可以复用同一条降噪链路，无需再次等待算法预热。滤镜进程启动前，麦克风沿用当前的系统路由。保护节点就绪后，如果选中的降噪仍在预热，内置麦克风会输出静音，直到有健康的降噪算法就绪。内置麦的试音流会提前接入，面板打开期间复用，开始录音前的采样直接丢弃。蓝牙耳麦和其他外接麦在点录音时才建立采集连接，录音结束就释放。游戏暂停一条已接通的录音流时会保留当前滤镜，方便立即恢复。

## 出问题时

- **面板显示「设置不可用，请重新安装并重启 Frame」**：WirePlumber 脚本还没加载。运行 `./install.sh`，然后重启头显。
- **自启动按钮是灰色的**：systemd 单元还没安装。运行 `./install.sh`。
- **新降噪模式是灰色的**。重启头显以加载安装后的 WirePlumber 配置。
- **显示「降噪暂不可用」**。可用 `systemctl --user status frame-mic-tuner-denoise.service` 查看服务。切换失败时会保留仍健康的降噪算法。降噪开启且没有健康算法可用时，内置麦克风暂时输出静音，降噪恢复后原有录音连接继续工作。要使用原始麦克风音频，可以明确选择关闭降噪。
- **自动增益是灰色的（「重启 Frame 后可切换自动增益」）**：安装后重启一次头显。
- **显示「回声消除暂不可用，自动增益已关闭」** 时，应用会暂时跳过回声消除，扬声器的声音可能被麦克风收进去。手动关闭自动增益后，当前输出的主链路、备用链路和故障恢复过程都会保持关闭。游戏持续占麦时也能切换回声消除和自动增益。关闭回声消除时，自动增益停止工作，重新开启回声消除时沿用当前输出保存的增益设置。
- **录音没有声音，或者对方完全听不到你**：检查头显混音器里的麦克风音量（只读，是安全的）：
  ```sh
  amixer -c 0 cget name='VA_DEC0 Volume'
  amixer -c 0 cget name='VA_DEC1 Volume'
  ```
  两者都应该是 `values=96`。如果是 `0`，麦克风实际上等于静音。本应用从不改混音器，但这些值曾经自己掉到 0。要改回去（请自行承担风险；先记下当前值和 `cget` 显示的 `max=`，再用你的头显平时的值，测试设备的值是 96）：
  ```sh
  amixer -c 0 cset name='VA_DEC0 Volume' 96
  amixer -c 0 cset name='VA_DEC1 Volume' 96
  ```
- **PipeWire 或 WirePlumber 重启后，SteamVR 或 Steam Link 完全没有声音**：在头显上重启 SteamVR（或重新连接 Steam Link）。声音会回来。
- **SteamOS 更新后完全没有声音**：如果 WirePlumber 报告当前版本的切换脚本加载失败，启动守卫会临时改用 SteamOS 原生配置。下次开机会重新尝试已安装的配置。如果问题持续，可通过 SSH 运行 `./uninstall.py`。如果卸载脚本不可用，可移除覆盖配置后重启头显：
  ```sh
  rm ~/.config/wireplumber/wireplumber.conf.d/90-frame-mic.conf
  ```
- **哪个应用里都没说话，却显示「使用中」**：任何在录音的应用都算，包括屏幕或声音录制。内部预热流不计入应用录音。
- **＋ 列表里没有防御龙版 Mic 或 Dragon Mic**：安装后把头显重启一次。
- **应用在运行，仪表盘上却没有防御龙图标**：SteamVR 有时会丢掉应用的仪表盘面板（例如仪表盘自己重启时）。应用每 3 秒检查一次并自己重建面板，等几秒再打开仪表盘。从 **＋** 再启动一次也会先检查并重建，然后打开面板。如果还是不出现，日志会说明原因（作为服务运行时用 `journalctl --user -u frame-mic-tuner -f`）。日志是日文，以「自己修復」开头的行表示「自我修复」。退出应用再启动也能修好。
- 日志：作为服务运行时用 `journalctl --user -u frame-mic-tuner -f`。要看手动启动的日志，先退出应用，再从 SSH 运行 `~/.local/bin/frame-mic-tuner`。
- **检查新版本失败，或者按「更新」没有反应**：`~/.cache/frame-mic-tuner/update.log` 里有详细过程，`~/.cache/frame-mic-tuner/update-check.json` / `update-state.json` 里是最后一次的原始回答。关掉 **检查新版本**（或在设置文件里写 `update_check: false`）只会停掉每天一次的自动检查，**立即检查** / **更新** 仍然可用。
- **插上耳机后设置没有切换**：应用只跟随 *默认* 声音输出。如果 SteamVR 仍从 Frame 扬声器出声，请在 **声音输出** 里对耳机按 **设为默认**（在 SteamVR 的音频设置里选也一样）。不是真实设备的输出（滤波器、虚拟输出）会被忽略。
- **USB-C 耳机的声音开头被切掉**：在 **声音输出** 里打开该输出的 **防止开头漏播**。如果没有改善，说明它对那个转接器不起作用，请把它关回去。

## 从电脑收集诊断

在电脑上的源码目录运行 `just logs`（需要 Python 3 和 OpenSSH）。首次输入 Steam Frame 的 IP，OpenSSH 会提示输入 `steamos` 用户的密码。成功后 IP 会保存在 `temp/steam-frame-ip`，下次直接复用。IP 变化时运行 `just logs <新 IP>`。

每次收集会在电脑的 `temp/logs/<UTC 时间戳>/` 创建一份诊断，包含应用和音频服务日志、PipeWire 路由图、WirePlumber 设置、音频节点运行采样、应用配置和安装状态，以及 `recordings/` 下已导出的 WAV。各项的采集结果见 `manifest.json`。排查实时路由时，先在头显复现问题，再趁麦克风仍在使用时运行命令。诊断通过 SSH 流式传回电脑，头显上无需写临时文件。

排查断音或切换设备时，运行 `just logs "" 20` 复用保存的 IP 并连续采样 20 秒。看到采样提示后，在头显里试录、通话或切换设备。打开 `audio/live/timeline.json` 查看每次采样的 UTC 时间、活动录音流、默认设备和处理设置，再对照同目录带时间戳的 `pw-top.txt`、完整路由图和 `journal.txt`。采样只读取音频栈状态，WAV 仍来自你手动导出的录音。

先看 `diagnostics/summary.json`，其中汇总了采集时的服务状态、tracker 就绪标记，以及采集窗口内出现过的警告。`diagnostics/events.txt` 保留最近七天系统日志中可读取的最多 2,000 条关键事件。路由验证确认正在录音的流能连到内置麦克风，并经过已选用的自定义滤镜。排查试录时，可以用面板进程 PID 和片段编号串起录音、回放和导出，导出事件里会附上 WAV 文件名。

排查负载高时的断音，先看 `filters.scheduling` 事件里的实际线程优先级。`realtime=0` 表示采样时音频线程以普通调度运行。用 `system/audio-threads.txt` 对比降噪服务与 PipeWire 的线程，再查看 `system/resources/` 中的 CPU 限流、内存压力和 OOM 计数。`journal/audio-memory.txt` 保存可读取的相关内存事件，采集受限时可查看 `manifest.json` 和对应的 `.stderr` 文件。

卸载后，在电脑上运行 `just check-clean`。它与 `just logs` 共用 `temp/steam-frame-ip`，也接受 `just check-clean <新 IP>`。脚本通过 SSH 只读检查安装目录、下载包、源码副本、进程、自启和 systemd 单元，以及 WirePlumber 的磁盘状态、配置和脚本、PipeWire 节点和默认设备。它检查系统和用户服务及 socket 的失败状态、音频栈的状态和重启计数，并使用本机 SteamOS 包数据库核对正在使用的原生音频文件。PulseAudio 兼容服务已经运行时，脚本会查询它的音频端点。退出码 `0` 表示检查范围内通过，`1` 表示发现残留或健康异常，`2` 表示缺少验证证据。

文件扫描遇到权限拒绝时，命令会另开一次 SSH 连接，用头显上的 `sudo` 只读复查这些路径。终端可能再次提示输入 SSH 或 `sudo` 密码。复查仍然无法读取的路径会标为 `UNVERIFIED`。音频检查使用 `steamos` 用户会话。

如有同一头显、同一次安装在卸载前用 `just logs` 保存的 `app/restore.json`，可运行 `just check-clean "" temp/logs/<时间戳>/app/restore.json`。空的 IP 参数复用缓存。检查会读取该诊断目录的服务状态、默认路由、VAD 和静音基线，并从采集时间起核对音频服务的停止和恢复记录。第三个参数可单独指定卸载开始前的时间，例如 `just check-clean "" path/to/restore.json "2026-12-24 04:40:00"`，以头显上的时间为准。缺少基线或可读日志时，相应项目会标为 `UNVERIFIED`。文件扫描覆盖已知安装及配置路径、记录过的自定义路径、头显用户主目录和常见安装位置。共享日志仍按 SteamOS 规则保留。

## 隐私

- 收音测试的录音默认只保存在内存中，退出应用后消失。手动导出的 48 kHz 单声道 WAV 存在 `~/.local/share/frame-mic-tuner/recordings/`。文件名包含从录音链路确认的降噪模式、测试音频编号和录音开始时的输出设备。在简单模式下开始录音时，还会加上 `simple`。如果录音中途更换了输入或降噪模式，或者录音链路无法完整确认，文件名会标记为 `mic-unknown` 和 `ns-unknown`，并在已知时用 `ns-setting-<mode>` 标记录音开始时选中的降噪设置。如果只有回声消除发生变化或无法确认，文件名会标记为 `ec-unknown` 和 `agc-unknown`。头显保留最近导出的 20 条，卸载时会一起清理。
- 录音时面板显示「● 录音中」。关掉面板，录音会马上停止。
- 预热流立即归还 PipeWire 缓冲，不保存录音或回放历史，也不发送音频。系统麦克风静音继续作用于应用使用的麦克风。
- 麦克风可能会录到周围人的声音。录音前请注意。
- 为了决定初始语言，启动时会读一次 Steam 的 `~/.steam/registry.vdf` 里的 `language` 行（只读）。
- 没有遥测。会用到网络的只有检查和下载本项目的更新：
  - **何时**：应用运行期间，如果启动时上次的回答已经超过 24 小时，会向 GitHub 询问，之后大约每天一次（失败后再过一小时重试）。按 **立即检查** 会马上询问。在 **更新** 里关掉 **检查新版本**（或在设置文件里写 `update_check: false`）后，自动检查停止，只有按 **立即检查** 或 **更新** 时才会连接。
  - **发送什么**：只向 `api.github.com` 发一条 HTTPS 请求，询问`swarmframe/frame-mic-tuner` 的最新发布。不含账号、标识或使用数据。和普通网页请求一样，GitHub 能看到你的 IP 地址和 `curl` 的 User-Agent。录音、设置和日志都不会发送。
  - **收到什么**：最新发布的版本号、发布页，以及文件名和链接。回答保存在 `~/.cache/frame-mic-tuner/update-check.json`。
  - **只有在按下更新并确认之后**，才会从 `github.com` / `*.githubusercontent.com` 下载该发布的安装包和 `SHA256SUMS`。
- 文件包括 `~/.config/frame-mic-tuner/config.json`、`~/.cache/frame-mic-tuner/` 中的更新数据，以及 `$XDG_RUNTIME_DIR` 中的进程锁。`~/.local/state/frame-mic-tuner/restore.json` 保存卸载所需的本地音频恢复记录。当前版本和上一版本的安装文件保存在 `~/.local/state/frame-mic-tuner/installations/`。

## 免责声明

- 请自行承担使用风险。本项目使用 AI 模型 Claude Opus 5.5 制作。我在自己的 Steam Frame 上测试过，但不能对你的设备上发生的事情负责。运行之前请自己阅读并检查代码。本软件不提供任何保证（见 [LICENSE](LICENSE)）。
- 它会改动：WirePlumber 的 `frame-mic.echo-cancel`、`frame-mic.auto-gain` 和 `frame-mic.noise-mode` 设置（旧版跟踪脚本沿用原来的两个降噪设置）（通过 `wpctl settings`），降噪正在使用的两个参数「VAD Threshold (%)」和「VAD Grace Period (ms)」以及消除持续噪声的「Strength (dB)」（通过 `pw-cli set-param`；音频或该服务重新启动时会恢复默认），以及主文件夹里的 WirePlumber 配置（用自己的脚本替换 SteamOS 的麦克风跟踪）。安装时还会加入 systemd 用户服务 `frame-mic-tuner-denoise.service`，它一直运行一个单独的小 PipeWire 进程，加载 `~/.local/lib/frame-mic-tuner/` 里的插件和无自动增益的回声消除（`./install.sh --uninstall` 会删除）。按下 **设为默认**、**使用此麦克风** / **切回内置麦克风** 或 **静音** / **取消静音** 时，会更改默认输出、默认麦克风或其静音（通过 `wpctl set-default` / `wpctl set-mute`，与 SteamVR 的音频设置相同）。当前输出的 **防止开头漏播** 打开期间，它会向该输出播放听不见的 5 Hz 声音（名为「Frame Mic Tuner keep-awake」的音频流）。除此之外，它只会在你要求时启用或停用自己的 systemd 用户单元，以及在从面板更新时，用一个短时的 systemd 用户单元（`frame-mic-tuner-update`）运行新发布的 `install.sh`。
- 安装时保持 PipeWire 和 WirePlumber 运行。卸载会重新加载这两个服务，以便在同一命令中恢复原生音频处理。安装和卸载均以普通用户执行，保留 `/etc` 和 ALSA 混音器设置。
- **更新**：通过 HTTPS 从 GitHub 仓库 `swarmframe/frame-mic-tuner` 下载最新发布的 `.tar.gz` 和 `SHA256SUMS`（只连接 GitHub 自己的主机），核对哈希之后才解压到 `~/.cache/frame-mic-tuner/update/`，并运行其中的 `install.sh`。更新会保留当前的 SteamVR 自启设置，先准备新版文件，并保留上一版本。服务启用或启动失败时，安装器会恢复原版本的文件、服务配置和自启链接。安装进程突然中断后，下次运行安装器会先完成恢复。如果没有 `SHA256SUMS`、哈希不符，或压缩包里有绝对路径、`..`、链接或特殊文件，它会拒绝并什么都不改。下载的文件结束后会删除。`SHA256SUMS` 是同一发布里的校验和，不是签名：能发现损坏或未下完的文件，但不能防止 GitHub 上的发布本身被替换。正在运行的应用不会重启：要使用新版本，请退出后再启动。具体步骤见 [frame-update.sh 的说明](vendor/frame-updater/frame-update.sh)。
- SteamOS 更新可能改变麦克风滤波器的构成。那时在本项目跟进之前，切换可能失效。排查时可在 WirePlumber 日志里查看切换脚本的加载结果及原生配置的回退结果（见「出问题时」）。`./uninstall.py` 会移除覆盖配置并重新加载 SteamOS 的原生音频处理。
- 这是非官方项目，与 Valve Corporation 没有关系，也未获其认可。Steam、Steam Frame、SteamOS、SteamVR 和 Steam Link 是 Valve Corporation 在美国和/或其他国家的商标和/或注册商标。这里使用这些名称只是为了说明本软件配合什么使用。

## 开发

准备好 ARM64 音频容器后，运行 `just e2e` 可自动操作面板并检查游戏收音、试音和设备切换。环境要求、分组命令和模拟范围见[音频 E2E 功能矩阵](docs/audio-e2e.md)。

在头显上构建：

```sh
cmake -G Ninja -S . -B build && ninja -C build
./build/frame-mic-tuner --help
```

不需要 SteamVR 的常用选项：`--print`、`--set-ns-vad N` / `--set-ns-grace N`（立刻应用降噪强度，不保存）、`--set-steady on|off` 和 `--set-steady-db N`（切换消除持续噪声 / 立刻应用其强度，强度不保存）、`--set-gain on|off`（切换回声消除的自动增益）、`--dump-png 路径`（把面板画成 PNG，可用 `--fake-output`、`--fake-switched`、`--fake-external-mic`、`--fake-steady on`、`--fake-steady-missing`、`--fake-gain off`、`--fake-gain-missing`、`--fake-denoise-stopped`、`--fake-update STATE` 等 `--fake-*` 做截图状态，并用 `--view` / `--overlay` 画其他画面）、`--test-record 3`（录 3 秒再播放）、`--contrast-report`（每一对颜色的 WCAG 对比度）和 `--version`。设计笔记、切换脚本的原理和测试结果在 [docs/DEVELOPMENT.ja.md](docs/DEVELOPMENT.ja.md)（日文）。

Release 构建保留编译器的速度优化，并在支持时启用链接时优化（LTO）和删除未使用的代码与数据。构建后，`ctest --test-dir build --output-on-failure` 会在不需要 SteamVR 和音频硬件的情况下运行原有的 `--self-test`、穷举所有组合的像素转换测试，以及消除持续噪声的测试（`tests/denoise_test.cpp`）。`./build/rgba-test --benchmark` 还会把转换耗时和以前的算法做比较。测试不会放进发布包；配置时加上 `-DBUILD_TESTING=OFF` 就不会构建它们。

### 发布

在装有 Docker 和 `just` 的 macOS 或 Linux 上运行 `just build`。它使用与 GitHub Actions 相同的 Linux ARM64 容器，运行 C++ 和 Python 测试，并生成 `dist/frame-mic-tuner-<version>.tar.gz` 和 `dist/SHA256SUMS`。将安装包复制到 Steam Frame，解压后在目录内运行 `./install.sh`。面板更新还需要发布附件中的 `SHA256SUMS`。

运行 `just up-version major`、`just up-version minor` 或 `just up-version patch` 更新根目录 `VERSION` 中的应用版本号，省略参数时默认升级补丁版本。在 `CHANGELOG.md` 新增 `## x.y.z (YYYY-MM-DD)` 小节，写明本次改动并提交这两个文件。在 GitHub Actions 手动运行 **Build Release**，将 `version` 填为 `VERSION` 中的值。流程会检查版本和包内的更新记录，然后上传两个文件，标签、标题和发布说明均为 `vx.y.z`。测试版可勾选 `prerelease`，GitHub 的最新发布查询会跳过预发布。

## 许可证

MIT，见 [LICENSE](LICENSE)。附带依赖和图标的许可见 [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)。变更记录见 [CHANGELOG.md](CHANGELOG.md)。

## 致谢

感谢原项目的开发者。本项目派生自[原项目](README.md#acknowledgments)。
