# Frame Mic Tuner

这是 Steam Frame 上的一块 SteamVR 仪表盘面板。戴着头显时，可以用它切换头显麦克风的回声消除和降噪。用耳机时关掉回声消除，口部杂音这类细小声音也能清楚地收进来；用 Frame 扬声器时再打开，避免扬声器的声音窜进麦克风。内置的收音测试会录下应用实际听到的几秒钟，方便当场对比设置。

[English](README.md) · [日本語](README.ja.md) · [Deutsch](README.de.md) · [Français](README.fr.md) · [Español](README.es.md) · [Italiano](README.it.md)

| 简单设置（预设） | 精细调整 |
|---|---|
| ![简单设置标签页](docs/v12-en-quick-speaker_2026-10-18_19-50-00.png) | ![精细调整标签页](docs/v12-en-fine_2026-10-18_19-50-00.png) |

### 演示视频（有声音）

Frame 扬声器播放暴风雪的声音，同时用收音测试录音，再把两段录音放出来听。第 1 段：降噪关闭（扬声器预设）。第 2 段：回声消除也关闭（耳机预设）。关掉回声消除后，扬声器里的暴风雪会进入麦克风。视频里的面板是日文。

https://github.com/user-attachments/assets/14b5e180-f417-4d90-85f5-6ba1dc573546

## 它能做什么

- **按声音输出分别记住设置**：面板会为每个音频输出单独记住 Frame 麦克风的设置（回声消除及其自动增益、用哪种降噪及其强度）：Frame 扬声器、USB-C 耳机或转接器、蓝牙耳机。输出一变（例如插上耳机并成为当前输出），即使面板关着，应用也会自己换上该输出保存的设置，并显示「已应用 %s 的设置」，同时给出 **撤销**。没见过的输出如果是 Frame 扬声器，就从 **Frame 扬声器** 预设开始，否则从 **耳机** 预设开始。
- **声音输出和麦克风**：上方的 **声音输出** 列出已连接的输出和以前用过的输出。选择设备可查看和修改设置。**设为默认** 会切换默认输出，**清除设置** 会删除未连接设备的设置。可用摇杆或拖动滚动列表。**麦克风** 用来选择应用使用的麦克风。回声消除和降噪仅适用于 Frame 内置麦克风，使用外接麦克风时可按 **切回内置麦克风**。
- **防止开头漏播**（在声音输出列表里）：有些 USB-C 耳机转接器（用 AB13X 确认过）在无声约 1 秒后会自己关闭功放，下一段声音的开头就听不到了。打开后，应用运行期间会持续向该输出播放听不见的 5 Hz 声音，让转接器的功放不会关闭。AB13X 转接器默认打开，其他输出默认关闭；安静时可能听到轻微的沙沙声，也会多耗一点电。
- **简单设置和精细调整**。**简单设置** 提供耳机和 Frame 扬声器预设。**精细调整** 可设置回声消除和自动增益，并在 **关**、**自带RNN**、**FFT-Legacy**、**FFT-v2** 和 **XiphRNN（实验）** 之间切换。面板会打开上次使用的标签页。
- **收音流程**：显示是否有应用正在使用麦克风，以及声音实际经过哪些处理（麦克风 → 音质调整 → 回声消除 → 降噪 → 应用），数据来自当前的 PipeWire 连接。**自动增益** 在回声消除内部运行，所以挂在回声消除这一格的下方；在精细调整里，开关下方有一行说明它只在回声消除开启时工作。
- **静音**：标题栏显示「使用中」「未使用」或红色的「静音中」（从 Steam、`wpctl`、aux 按钮或其他地方静音都一样），旁边就是 **静音** / **取消静音**。
- **收音测试**：最多录 10 秒应用最终收到的声音，在面板里保留最近 5 条，并用当前输出播放。每条录音可以手动导出 WAV。
- **应用与更新**（右上角按钮；粉色圆点表示有内容要看）：当前版本、**立即检查** 和 **更新**、**检查新版本** 开关，以及作者的其他 Steam Frame 应用。和本应用配合的 frame-aux-shortcuts（用 aux 按钮切换麦克风静音）排在最前，其他应用点一下就能打开。安装时会先给出确切命令，再在 Konsole 里打开安装程序。
- 界面语言有日语、英语、简体中文、德语、法语、西班牙语和意大利语。文字和控件满足 WCAG 2.x AA 对比度。

为什么需要它：应用使用麦克风时，SteamOS 会让声音经过音质调整、回声消除和降噪。回声消除会大幅削弱细小声音，降噪会把不像人声的声音变成无声。用耳机时没有需要消除的扬声器声音，关掉回声消除能让更多说话声通过。RNN 降噪还可能滤掉呼吸声和耳语（在 Frame 上实测，即使调到最弱，呼吸声也降低了 10–55 dB）；**FFT-Legacy** 只降低一直在响的背景声（默认强度下约 20 dB），呼吸声和耳语基本保留（只降低 0–1.4 dB）。SteamOS 的回声消除里还内置了自动增益控制，用 Frame 扬声器时传给应用的声音比用耳机时更响（用正常音量说话时实测约 6 dB，具体随说话音量而变），所以在 VRChat 等应用里每换一次输出就要调一次麦克风音量；关掉 **自动增益**，就能在 Frame 扬声器上保留回声消除，同时声音大小和用耳机时基本一致。

## 需要准备

- 一台打开了开发者模式并能 SSH 登录的 Steam Frame（设置 > 系统 > 开发者模式，然后在开发者项里设置密码）。请用不易猜到的密码：打开 SSH 后，同一网络里知道密码的人都能登录头显。
- 头显上的 SteamVR。从源码构建（见下文）需要 cmake、ninja、g++、pkg-config，以及 cairo、FreeType、Fontconfig、PipeWire 和 Vulkan 的开发文件，SteamOS 里已经带了。下载的发行版一个都不需要。

## 安装

### 最简单：只在 Frame 里安装（推荐）

不需要电脑。在 Frame 的 Konsole 里（底部栏的 ＋ → 程序列表 → Konsole）输入下面的命令，按 Enter，在菜单里选 **3**（frame-mic-tuner）。

```sh
curl -fsSL https://frame.sasaken1102s.net | sh
```

- 第一次请先到 Steam 设置 → 系统 → 打开「Enable Developer Mode」（关掉时，＋ 列表里不会出现 Konsole）。
- 其他应用（frameeyeosc、frame-jp-keyboard、frame-perf-overlay、frame-aux-shortcuts）也可以从同一个菜单安装。
- 可以先看脚本内容：`curl -fsSL https://frame.sasaken1102s.net/i | less`。
- 更新时再运行同一条命令并选同一个编号。卸载用菜单里的 `u`。
- 分步说明和视频：https://frame.sasaken1102s.net
- 不想回答提问：`curl -fsSL https://frame.sasaken1102s.net | sh -s -- install mic`

装上的内容和选项与下面的「从电脑安装」相同（它会替你运行 `install.sh`）。

### 从电脑安装

从[发布页](https://github.com/sasaken1102r/frame-mic-tuner/releases)下载 `frame-mic-tuner-<version>.tar.gz`，复制到头显，例如从电脑：

```sh
scp frame-mic-tuner-*.tar.gz steamos@<头显IP>:
```

然后在头显上（`ssh steamos@<头显IP>`）：

```sh
tar xzf frame-mic-tuner-*.tar.gz
cd frame-mic-tuner
./install.sh
```

也可以在头显上从源码构建：

```sh
git clone https://github.com/sasaken1102r/frame-mic-tuner.git
cd frame-mic-tuner
./install.sh
```

然后 **把头显重启一次**，让 WirePlumber 加载切换脚本。游玩时不要手动重启 PipeWire 或 WirePlumber：SteamVR 和 Steam Link 会没有声音。如果已经这样了，在头显上重启 SteamVR（或重新连接 Steam Link），声音就会回来。

不需要 sudo。`install.sh` 把所有东西放进主文件夹（`~/.local/bin`、`~/.local/share`、`~/.config`），所以 SteamOS 更新不会把它删掉。手动更新：下载新的发布包，再运行一次它的 `install.sh`（源码目录里则是 `git pull && ./install.sh`）。也可以在面板的 **应用与更新** 里，出现新版本时按 **更新**。0.1.0 没有更新按钮，所以从 0.1.0 到 0.2.0 这一次必须手动更新。

会装上这些：

- 应用本体、仪表盘 **＋**（启动程序）列表里的一项，以及图标
- 一个随 SteamVR 一起启动的 systemd 用户单元（你打开之前不会启用；见下文）
- WirePlumber 脚本和配置（`contrib/wireplumber/`），用来替换 SteamOS 的麦克风跟踪，使回声消除（及其自动增益）和降噪可以切换。除此之外的行为与原来相同。
- 共用的更新脚本（`~/.local/share/frame-mic-tuner/frame-update.sh`，来自 `vendor/frame-updater/`），供 **应用与更新** 使用
- 三个 LADSPA 插件安装在 `~/.local/lib/frame-mic-tuner/`。systemd 用户服务 `frame-mic-tuner-denoise.service` 在独立的 PipeWire 进程中加载插件和无自动增益的回声消除。应用录音时，只有选中的降噪模式处理音频。

### 卸载

卸载默认执行完整清理，无需加 `--purge`。卸载成功后，安装、更新和运行产生的应用专属文件与状态都应清除，包括旧版本留下的专属数据。重新安装时从初始应用设置开始。

在解压目录或源码目录运行 `./uninstall.py`。也可运行安装后的 `~/.local/bin/frame-mic-tuner-uninstall`，或使用新版的 `./install.sh --uninstall`。三个入口执行同一个完整的卸载流程，以安装时的用户运行即可。

脚本先停止面板、滤波和更新进程，再删除服务、自启、启动器、程序、配置、运行时文件、更新日志和应用专用缓存。卸载会重启 PipeWire、WirePlumber 和此前运行的 PulseAudio 兼容服务。SteamOS 当前的默认输入与输出选择会保留。脚本移除 WirePlumber 中的应用专属条目，恢复 Valve 原生麦克风策略，并等待默认输入和输出设备就绪。如果当前 SteamOS 仍提供 RNN 降噪控件，脚本会写回安装时读到的人声门槛和延长收音设置。游戏或串流的声音可能短暂断开。

静音只恢复本程序实际改动过的麦克风。有设备时可直接恢复，外接设备离线时则核对 WirePlumber 保存的对应输入路由或节点，确认静音仍是本程序最后写的值后才改回去。找不到匹配记录时，脚本会打印设备名并完成卸载。核验通过后才删除已安装的卸载器、恢复记录和发行包清单内的解压文件。

应用列表、图标和更新文件默认都在 `~/.cache/frame-mic-tuner/`，卸载会一起删除。系统按自己的规则保留共享日志和崩溃转储。旧版共享的 `frame-apps` 缓存、其他应用的数据、源码和手工构建产物，以及用户主动下载的压缩包或导出的文件均保留。

## 用法

1. 打开 SteamVR 仪表盘，按 **＋**（启动程序），选择 **Frame Mic Tuner**。仪表盘底部一排会出现 **Mic** 图标，选中它打开面板。已经在运行时再启动一次，只会打开面板。
2. **声音输出** 按钮显示你正在收听的输出。在 **简单设置** 的「<输出> 的预设」下，选择 **耳机** 或 **Frame 扬声器**。这是预设：它们把回声消除和降噪设成建议值（每张卡片上的标签会写出来）；已保存的降噪参数会保留。应用会记住该输出的选择，下次回到这个输出时会自动切换。想细调就换到 **精细调整**。如果这时的设置和两个预设都不一样，简单设置会显示「正在使用自定义设置」。
   - **关** 跳过降噪。**自带RNN** 使用 SteamOS 的人声降噪。**FFT-Legacy** 保留原算法和已有设置。**FFT-v2** 更快跟踪底噪变化，并保护持续发声和轻声起音。**XiphRNN（实验）** 使用独立的 Xiph RNNoise 模型，没有额外的人声门限。
   - 选 **自带RNN** 时，拖动 **人声门槛** 和 **延长收音** 来调节。SteamOS 的默认是 23% 和 500 毫秒；**恢复默认** 可以改回去。降噪关闭时它们显示为灰色，不起作用。
   - **FFT-Legacy** 和 **FFT-v2** 按输出共用 **降噪强度**（0–40 dB，默认 20 dB）。强度越大，底噪压得越低。升级后重启一次头显，即可加载新模式。
   - **自动增益**（在回声消除旁边）是 SteamOS 回声消除里的自动增益控制。它在 SteamOS 和两个预设里都是开着的。关闭后，应用会改用它自己的同一个回声消除，只是关闭了自动增益控制，这样它不会自己把你的声音调大。它只存在于回声消除之内，所以回声消除关闭时它是灰色的。刚安装后，在重启一次头显之前它是灰色的。
   - 两个 FFT 模式都尽量保留呼吸声和耳语。默认强度下，**FFT-Legacy** 可能压低长音，风扇升档后也需要几秒才能跟上。
   - SteamOS 的音频每次重新启动（例如重启之后）都会把人声门槛和延长收音恢复成默认；降噪强度也会在它的服务重新启动时回到 20 dB。应用按输出保存你的值，并在启动时和输出变化时再设上去，所以只在应用运行期间有效。如果希望一直有效，请打开 **随 SteamVR 启动**。应用没在运行时，用的是 SteamOS 的默认值。
   - 应用自己切换之后，简单设置会显示「已应用 <输出> 的设置」。**撤销** 会恢复切换前的设置，并把那个值重新记成这个输出的设置。
3. **声音输出**（左上）：打开「选择声音输出」。按一行即可查看该输出的设置（现在没连接的输出也可以改；下次它成为输出时会用上）。**设为默认** 与 SteamVR 的音频设置一样，把该输出设为默认。**清除设置** 会删除未连接输出里记住的设置。**防止开头漏播**（除 Frame 扬声器以外的每一行）用来切换是否向该输出播放听不见的声音。用摇杆或拖动来滚动。
4. **麦克风**（声音输出旁边）：**使用此麦克风** 选择应用录音用的麦克风。只要不是 Frame 内置麦克风，回声消除和降噪就不会生效，设置卡片会提供 **切回内置麦克风**。
5. **静音** / **取消静音**（上方，状态旁边）：立刻静音或取消默认麦克风的静音，不再确认。
6. **收音测试**：按 **录音**，说几句，再按 **停止**（10 秒后会自己停）。换一个设置再录一次，用每一行的 ▶ 对比。按该行的 **导出 WAV** 保留样本。关掉面板，录音会马上停止。
7. **随 SteamVR 启动**（底部一行）：打开后，以后会随 SteamVR 自动启动。也可以用 `./install.sh --autostart` 启用。
8. **语言**：面板一开始跟随 Steam Frame 的语言（Steam 设为日语、简体中文、德语、法语、西班牙语或意大利语时用该语言，否则用英语）。用左下角的菜单更改（日本語、English、简体中文、Deutsch、Français、Español、Italiano），选择会被保存。
9. **退出**：按两次，或者把指针放在仪表盘的 Mic 图标上选择关闭。
10. **应用与更新**（右上；**麦克风设置** 返回）。**本应用** 显示正在运行的版本。**立即检查** 会马上查找更新（**检查新版本** 关掉时也能用）。
    - 有新版本时，方框会出现强调色边框，并写着「有新版本 X」。按 **更新**，它会问「要更新到 X 吗？」，并给出 **取消** 和 **更新**（3 秒后问题会自己消失）。再按一次 **更新** 开始。方框随后显示进度（「更新中：正在下载」等）。
    - 安装过程中面板保持打开，继续运行旧版本。出现「已安装 X。重启应用后生效」后，按两次 **退出**，再从 **＋** 重新启动（重启 SteamVR 也一样）。如果那条提示还在，用 **关闭** 去掉。新版本如果改了 WirePlumber 脚本，也要重启头显（方框会提醒，更新日志会写明有没有改）。
    - 如果显示「这个版本不能从这里安装」（发布里没有 `SHA256SUMS` 或没有安装包），请按「安装」一节手动更新；方框会给出发布页。
    - 更新失败时，方框变成红框，说明原因，并写明没有改动任何东西，同时提供 **重试** 和 **关闭**。如果只是检查失败（例如没有网络），只有文字变红，**立即检查** 仍然可以按。
    - **检查新版本** 开 / 关：关掉后，每天一次的检查和应用列表的获取都会停止（见「隐私」）。
    - **配套应用** 会显示 frame-aux-shortcuts（用 aux 按钮切换麦克风静音），没装时可以按 **安装**。「sasaken@ 的 Frame 应用」打开完整列表。**安装** 和 **打开安装程序** 会先显示确切命令；**在 Konsole 中打开** 再在 Konsole 里运行，进度显示在 Konsole 中。不使用 sudo，只安装到主文件夹。

也可以用 SSH 改设置：

```sh
wpctl settings --save frame-mic.echo-cancel false        # 耳机：关闭回声消除
wpctl settings --save frame-mic.echo-cancel true         # 扬声器：打开回声消除（默认）
wpctl settings frame-mic.noise-mode 4                   # 选择 FFT-v2
wpctl settings --save frame-mic.noise-mode               # 保存当前模式
wpctl settings --save frame-mic.auto-gain false          # 关闭回声消除的自动增益控制（默认：开）
~/.local/bin/frame-mic-tuner --print                     # 当前值、麦克风是否在用、收音流程、输出及其保存的设置
```

降噪模式取值为 `1` 关、`2` 自带RNN、`3` FFT-Legacy、`4` FFT-v2、`5` XiphRNN。取值 `0` 会读取旧版的 `frame-mic.noise-suppression` 和 `frame-mic.steady-noise`，两者都打开时使用 FFT-Legacy。

这样改的值（或用 aux 按钮改的）会在面板打开时被注意到，最晚在输出变化时注意到，并记成当前输出的设置。

## 出问题时

- **面板显示「设置不可用，请重新安装并重启 Frame」**：WirePlumber 脚本还没加载。运行 `./install.sh`，然后重启头显。
- **自启动按钮是灰色的**：systemd 单元还没安装。运行 `./install.sh`。
- **新降噪模式是灰色的**。重启头显以加载安装后的 WirePlumber 配置。
- **显示「降噪暂不可用」**。可用 `systemctl --user status frame-mic-tuner-denoise.service` 查看服务。录音时，自定义降噪不可用会回退到 SteamOS 自带 RNN。如果麦克风链路仍接不通，WirePlumber 会在本次录音期间绕过滤镜。
- **自动增益是灰色的（「重启 Frame 后可切换自动增益」）**：安装后重启一次头显。
- **显示「自动增益仍开启」**。自定义回声消除或其音频链路不可用。WirePlumber 会尝试切回带自动增益的 SteamOS 回声消除，通话中的麦克风音量可能变化。
- **录音没有声音，或者对方完全听不到你**：检查头显混音器里的麦克风音量（只读，是安全的）：
  ```sh
  amixer -c 0 cget name='VA_DEC0 Volume'
  amixer -c 0 cget name='VA_DEC1 Volume'
  ```
  两者都应该是 `values=96`。如果是 `0`，麦克风实际上等于静音。本应用从不改混音器，但这些值曾经自己掉到 0。要改回去（请自行承担风险；先记下当前值和 `cget` 显示的 `max=`，再用你的头显平时的值，作者的头显是 96）：
  ```sh
  amixer -c 0 cset name='VA_DEC0 Volume' 96
  amixer -c 0 cset name='VA_DEC1 Volume' 96
  ```
- **PipeWire 或 WirePlumber 重启后，SteamVR 或 Steam Link 完全没有声音**：在头显上重启 SteamVR（或重新连接 Steam Link）。声音会回来。
- **SteamOS 更新后完全没有声音**：切换脚本是作为 WirePlumber 的必要部分加载的。如果更新让脚本无法加载，WirePlumber 可能一起停掉。可通过 SSH 运行 `./uninstall.py`。如果卸载脚本不可用，可移除覆盖配置后重启头显：
  ```sh
  rm ~/.config/wireplumber/wireplumber.conf.d/90-frame-mic.conf
  ```
- **哪个应用里都没说话，却显示「使用中」**：任何在录音的应用都算，包括屏幕或声音录制。SteamOS 会对它们全部打开这些处理。
- **＋ 列表里没有 Frame Mic Tuner**：安装后把头显重启一次。
- **应用在运行，仪表盘上却没有 Mic 图标**：SteamVR 有时会丢掉应用的仪表盘面板（例如仪表盘自己重启时）。应用每 3 秒检查一次并自己重建面板，等几秒再打开仪表盘。从 **＋** 再启动一次也会先检查并重建，然后打开面板。如果还是不出现，日志会说明原因（作为服务运行时用 `journalctl --user -u frame-mic-tuner -f`）。日志是日文，以「自己修復」开头的行表示「自我修复」。退出应用再启动也能修好。
- 日志：作为服务运行时用 `journalctl --user -u frame-mic-tuner -f`。要看手动启动的日志，先退出应用，再从 SSH 运行 `~/.local/bin/frame-mic-tuner`。
- **检查新版本失败，或者按「更新」没有反应**：`~/.cache/frame-mic-tuner/update.log` 里有详细过程，`~/.cache/frame-mic-tuner/update-check.json` / `update-state.json` 里是最后一次的原始回答。关掉 **检查新版本**（或在设置文件里写 `update_check: false`）只会停掉每天一次的自动检查，**立即检查** / **更新** 仍然可用。
- **插上耳机后设置没有切换**：应用只跟随 *默认* 声音输出。如果 SteamVR 仍从 Frame 扬声器出声，请在 **声音输出** 里对耳机按 **设为默认**（在 SteamVR 的音频设置里选也一样）。不是真实设备的输出（滤波器、虚拟输出）会被忽略。
- **USB-C 耳机的声音开头被切掉**：在 **声音输出** 里打开该输出的 **防止开头漏播**。如果没有改善，说明它对那个转接器不起作用，请把它关回去。
- **安装其他应用时出现「无法打开 Konsole」**：Konsole 需要开发者模式（Steam 设置 → 系统 → Enable Developer Mode）。

## 从电脑收集诊断

在电脑上的源码目录运行 `just logs`（需要 Python 3 和 OpenSSH）。首次输入 Steam Frame 的 IP，OpenSSH 会提示输入 `steamos` 用户的密码。成功后 IP 会保存在 `temp/steam-frame-ip`，下次直接复用。IP 变化时运行 `just logs <新 IP>`。

每次收集会在电脑的 `temp/logs/<UTC 时间戳>/` 创建一份诊断，包含应用和音频服务日志、PipeWire 路由图、WirePlumber 设置、音频节点运行采样、应用配置和安装状态，以及 `recordings/` 下已导出的 WAV。各项的采集结果见 `manifest.json`。排查实时路由时，先在头显复现问题，再趁麦克风仍在使用时运行命令。诊断通过 SSH 流式传回电脑，头显上无需写临时文件。

## 隐私

- 收音测试的录音默认只保存在内存中，退出应用后消失。手动导出的 48 kHz 单声道 WAV 存在 `~/.local/share/frame-mic-tuner/recordings/`。文件名包含录音开始时的设备、EC／AGC、降噪模式和可读取的参数。头显保留最近导出的 20 条，卸载时会一起清理。
- 录音时面板显示「● 录音中」。关掉面板，录音会马上停止。
- 麦克风可能会录到周围人的声音。录音前请注意。
- 为了决定初始语言，启动时会读一次 Steam 的 `~/.steam/registry.vdf` 里的 `language` 行（只读）。
- 没有遥测。会用到网络的只有检查新版本和获取应用列表（如下）：
  - **何时**：应用运行期间，如果启动时上次的回答已经超过 24 小时，会向 GitHub 询问，之后大约每天一次（失败后再过一小时重试）。按 **立即检查** 会马上询问。在 **应用与更新** 里关掉 **检查新版本**（或在设置文件里写 `update_check: false`）后，自动检查停止，只有按 **立即检查** 或 **更新** 时才会连接。
  - **发送什么**：只向 `api.github.com` 发一条 HTTPS 请求，询问本项目的最新发布。不含账号、标识或使用数据。和普通网页请求一样，GitHub 能看到你的 IP 地址和 `curl` 的 User-Agent。录音、设置和日志都不会发送。
  - **收到什么**：最新发布的版本号、发布页，以及文件名和链接。回答保存在 `~/.cache/frame-mic-tuner/update-check.json`。
  - **只有在按下更新并确认之后**，才会从 `github.com` / `*.githubusercontent.com` 下载该发布的安装包和 `SHA256SUMS`。
- **检查新版本** 打开时，还会从 `frame.sasaken1102s.net` 获取作者的其他 Steam Frame 应用列表和图标（最多每小时一次，保存在 `~/.cache/frame-mic-tuner/`）。这是一条不附加任何内容的 HTTPS GET（`curl -q --proto =https --max-redirs 0`）：和 GitHub 一样，`frame.sasaken1102s.net` 能看到你的 IP 地址和 `curl` 的 User-Agent，除此之外什么都不发送。关掉 **检查新版本** 后这也停止，面板会显示上次取到的列表或内置列表。从 **应用与更新** 安装其他应用时，会打开 Konsole 并运行确认画面上的安装命令，在 Konsole 里连接 `frame.sasaken1102s.net` 和 GitHub。
- 文件包括 `~/.config/frame-mic-tuner/config.json`、`~/.cache/frame-mic-tuner/` 中的应用列表与更新数据，以及 `$XDG_RUNTIME_DIR` 中的进程锁。`~/.local/state/frame-mic-tuner/restore.json` 保存卸载所需的本地音频恢复记录。当前版本和上一版本的安装文件保存在 `~/.local/state/frame-mic-tuner/installations/`。

## 免责声明

- 请自行承担使用风险。本项目使用 AI 模型 Claude Opus 5.5 制作。我在自己的 Steam Frame 上测试过，但不能对你的设备上发生的事情负责。运行之前请自己阅读并检查代码。本软件不提供任何保证（见 [LICENSE](LICENSE)）。
- 它会改动：WirePlumber 的 `frame-mic.echo-cancel`、`frame-mic.auto-gain` 和 `frame-mic.noise-mode` 设置（旧版跟踪脚本沿用原来的两个降噪设置）（通过 `wpctl settings`），降噪正在使用的两个参数「VAD Threshold (%)」和「VAD Grace Period (ms)」以及消除持续噪声的「Strength (dB)」（通过 `pw-cli set-param`；音频或该服务重新启动时会恢复默认），以及主文件夹里的 WirePlumber 配置（用自己的脚本替换 SteamOS 的麦克风跟踪）。安装时还会加入 systemd 用户服务 `frame-mic-tuner-denoise.service`，它一直运行一个单独的小 PipeWire 进程，加载 `~/.local/lib/frame-mic-tuner/` 里的插件和无自动增益的回声消除（`./install.sh --uninstall` 会删除）。按下 **设为默认**、**使用此麦克风** / **切回内置麦克风** 或 **静音** / **取消静音** 时，会更改默认输出、默认麦克风或其静音（通过 `wpctl set-default` / `wpctl set-mute`，与 SteamVR 的音频设置相同）。当前输出的 **防止开头漏播** 打开期间，它会向该输出播放听不见的 5 Hz 声音（名为「Frame Mic Tuner keep-awake」的音频流）。除此之外，它只会在你要求时启用或停用自己的 systemd 用户单元，在你确认安装其他应用时用 Konsole 打开安装程序，以及在从面板更新时，用一个短时的 systemd 用户单元（`frame-mic-tuner-update`）运行新发布的 `install.sh`。
- 安装时保持 PipeWire 和 WirePlumber 运行。卸载会重新加载这两个服务，以便在同一命令中恢复原生音频处理。安装和卸载均以普通用户执行，保留 `/etc` 和 ALSA 混音器设置。
- **更新**：通过 HTTPS 从 GitHub 下载最新发布的 `.tar.gz` 和 `SHA256SUMS`（只连接 GitHub 自己的主机），核对哈希之后才解压到 `~/.cache/frame-mic-tuner/update/`，并运行其中的 `install.sh`。更新会保留当前的 SteamVR 自启设置，先准备新版文件，并保留上一版本。服务启用或启动失败时，安装器会恢复原版本的文件、服务配置和自启链接。安装进程突然中断后，下次运行安装器会先完成恢复。如果没有 `SHA256SUMS`、哈希不符，或压缩包里有绝对路径、`..`、链接或特殊文件，它会拒绝并什么都不改。下载的文件结束后会删除。`SHA256SUMS` 是同一发布里的校验和，不是签名：能发现损坏或未下完的文件，但不能防止 GitHub 上的发布本身被替换。正在运行的应用不会重启：要使用新版本，请退出后再启动。具体步骤见 [frame-update.sh 的说明](vendor/frame-updater/frame-update.sh)。
- SteamOS 更新可能改变麦克风滤波器的构成。那时在本项目跟进之前，切换可能失效。因为切换脚本是 WirePlumber 的必要部分，脚本无法加载时也可能让头显完全没有声音（见「出问题时」）。`./uninstall.py` 会移除覆盖配置并重新加载 SteamOS 的原生音频处理。
- 这是非官方项目，与 Valve Corporation 没有关系，也未获其认可。Steam、Steam Frame、SteamOS、SteamVR 和 Steam Link 是 Valve Corporation 在美国和/或其他国家的商标和/或注册商标。这里使用这些名称只是为了说明本软件配合什么使用。

## 开发

在头显上构建：

```sh
cmake -G Ninja -S . -B build && ninja -C build
./build/frame-mic-tuner --help
```

不需要 SteamVR 的常用选项：`--print`、`--set-ns-vad N` / `--set-ns-grace N`（立刻应用降噪强度，不保存）、`--set-steady on|off` 和 `--set-steady-db N`（切换消除持续噪声 / 立刻应用其强度，强度不保存）、`--set-gain on|off`（切换回声消除的自动增益）、`--dump-png 路径`（把面板画成 PNG，可用 `--fake-output`、`--fake-switched`、`--fake-external-mic`、`--fake-steady on`、`--fake-steady-missing`、`--fake-gain off`、`--fake-gain-missing`、`--fake-denoise-stopped`、`--fake-update STATE` 等 `--fake-*` 做截图状态，并用 `--view` / `--overlay` 画其他画面）、`--test-record 3`（录 3 秒再播放）、`--contrast-report`（每一对颜色的 WCAG 对比度）和 `--version`。设计笔记、切换脚本的原理和测试结果在 [docs/DEVELOPMENT.ja.md](docs/DEVELOPMENT.ja.md)（日文）。

更新机制（`vendor/frame-updater/`）、共用的界面部件（`vendor/frame-ui/`）和作者其他应用的列表（`vendor/frame-apps/`）是从私有的共用仓库复制来的。不要手动修改这些副本。各自的 `verify.sh`（由 `scripts/package.sh` 运行）会检查它们有没有被改过。

Release 构建保留编译器的速度优化，并在支持时启用链接时优化（LTO）和删除未使用的代码与数据。构建后，`ctest --test-dir build --output-on-failure` 会在不需要 SteamVR 和音频硬件的情况下运行原有的 `--self-test`、穷举所有组合的像素转换测试，以及消除持续噪声的测试（`tests/denoise_test.cpp`）。`./build/rgba-test --benchmark` 还会把转换耗时和以前的算法做比较。测试不会放进发布包；配置时加上 `-DBUILD_TESTING=OFF` 就不会构建它们。

### 发布

在装有 Docker 和 `just` 的 macOS 或 Linux 上运行 `just build`。它使用与 GitHub Actions 相同的 Linux ARM64 容器，校验内置依赖，运行 C++ 和 Python 测试，并生成 `dist/frame-mic-tuner-<version>.tar.gz` 和 `dist/SHA256SUMS`。将安装包复制到 Steam Frame，解压后在目录内运行 `./install.sh`。面板更新还需要发布附件中的 `SHA256SUMS`。

运行 `just up-version major`、`just up-version minor` 或 `just up-version patch` 更新根目录 `VERSION` 中的应用版本号，省略参数时默认升级补丁版本。在 `CHANGELOG.md` 新增 `## x.y.z (YYYY-MM-DD)` 小节，写明本次改动并提交这两个文件。在 GitHub Actions 手动运行 **Build Release**，将 `version` 填为 `VERSION` 中的值。流程会检查版本和包内的更新记录，然后上传两个文件，标签、标题和发布说明均为 `vx.y.z`。测试版可勾选 `prerelease`，GitHub 的最新发布查询会跳过预发布。

## 许可证

MIT。见 [LICENSE](LICENSE)。附带的 OpenVR 头文件（`third_party/openvr/`）是 Valve Corporation 的 BSD-3-Clause。语言菜单的图标（`assets/heroicons-language-16-solid.svg`，也编进了程序）来自 Tailwind Labs 的 [Heroicons](https://github.com/tailwindlabs/heroicons)，MIT。`vendor/frame-updater/`、`vendor/frame-ui/` 和 `vendor/frame-apps/`（包括编进程序的其他应用图标）是作者自己代码的副本，与本仓库其余部分一样是 MIT。附带的头文件及其使用的库的许可证列在 [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md)。变更记录在 [CHANGELOG.md](CHANGELOG.md)。
