# PvZ2 ECLISE 9.8.1 LZT Patches (armeabi-v7a)

Plants vs. Zombies 2（ECLISE 9.8.1 / ROW 9.8.1 汉化适配，**armeabi-v7a**）设置框架与补丁的源码/构建发布仓库。

> 仅发布补丁代码与已构建的签名安装包；不包含游戏原版 APK、OBB 或任何商业游戏资源。安装需要你自行准备对应的 ECLISE 9.8.1 / ROW 9.8.1 底包（仅 `armeabi-v7a`）。

## 下载安装包

前往 [Releases](../../releases) 下载：

| 文件 | 说明 | 大小 | MD5 |
|---|---|---|---|
| `ECLISE_framework_signed.apk` | PvZ2 ECLISE 9.8.1 已内嵌本框架的签名 APK（仅 `lib/armeabi-v7a`） | 32,237,638 B | `89b8c38a1d9b68b8dd67f1d5ff36a6db` |
| `ROW_981_framework_signed.apk` | ROW 9.8.1 已内嵌本框架的签名 APK（仅 `lib/armeabi-v7a`） | 30,412,505 B | `584041c9cbacd99742a765b70e1d7c8d` |

> 两个 APK 均使用同一发布签名，可直接覆盖安装同签名的旧版本；**不要**直接覆盖官方/其他签名版本。安装前建议备份存档。

## 功能一览

在游戏「设置 → 补丁（Patches）」页内集中配置，配置持久化：

- **语言 / 视角**：English/简体中文即时切换；高视角/低视角切换（`UseHighViewAngle` 使用框架本地文件 `lzt_view_angle.cfg` 持久化，防止重启丢失）；镜头居中（CenterLawnCamera，保存关卡重进由 DEFER 路径重新应用）。
- **字形缓存**：自动清理（图鉴切换时）/ 立即清理一次（v7a 真机可用；旧 CDN cave 已避免，真机 CDN 选项仅保存设置、不生效）。
- **自动拾取与延迟**：自动拾取掉落阳光/金币（不拾取阳光炸弹），4 档 0.5/1/1.5/2 秒延迟；延迟独立同步到 `lzt_auto_pickup.cfg`。
- **RFL 功能**：强制最大缩放、镜头居中、目标 60 FPS、每关重播关卡对话、禁用内购与叶绿素购买提示、显示性能浮层、性能浮层四角位置（左上/右上/左下/右下）。
- **性能浮层**：两行 `FPS: xx` 与 `<used>/<total>MB`（无 Memory/Glyph 字样），四角可选；启动即读取持久化配置，无需先打开 Patches 页。
- **卡牌冷却倒计时**：非传送带关卡在左侧卡槽中心显示黄色倒计时（含冷却占位排序）；启动即读取开关，无需进入 Patches 页。
- **植物血量数字**：红色数字显示植物当前血量（单数值，无血条/上限）；按 Board/Graphics 引擎公式动态换算 X/Y 与高/低视角缩放，手机上在植物所在格内底部显示；暂停界面与过关/奖励（新植物展示等不渲染植物的界面）隐藏，恢复后自动显示。

### 已知限制 / 未完成
- 仅发布 `armeabi-v7a`（手机验证路径）；`arm64-v8a` 只编译保留，未在 arm64 真机验证。
- 僵尸/障碍物血量**尚未实现**（已定位 Zombie 生命值字段，但尚未找到可靠枚举/坐标路径）。
- 暂停隐藏依靠全局时钟冻结 ≥4 帧判断；若个别设备暂停仍推进该时钟，需要进一步改用 Board 暂停标志。
- 真机 CDN 外置覆盖当前不生效（`legacy_patches` 为避免真机 SIGABRT 已跳过 CDN cave；`CDNLoadRTON` 仅 arm64 实现）。
- 截图/报告中的调试日志会写入：`/sdcard/Android/data/com.ea.game.pvz2_app/files/settingsframework.log`。

## 仓库结构

```
src/jni/       框架 C++ 源码（Android.mk、补丁模块、语言/视角/自动拾取/冷却/血量/RFL 等）
src/iOS/       上游 iOS 端源码与历史文档（仅保留参考，本次未构建）
src/tests/     上游测试脚本
src/docs/      上游文档与偏移资料
src/dist/      预构建 .so（armeabi-v7a 为本次发布目标；arm64 仅参考）
src/README.md  → docs/上游框架README.md（保留原上游说明）
tools/         package_release.py（重打包+对齐+签名）、gen_i18n_packs.py
release/       本地构建出的两个 APK（GitHub Release 附件源）
docs/          本轮开发报告、交接报告
```

## 构建

环境：Linux/Windows MSYS + Python 3 + Android NDK r26b。

```bash
cd src
python build_variants.py --ndk /path/to/android-ndk-r26b
```

产物位于 `src/dist/release/armeabi-v7a/libsettingsframework.so`（arm64 为编译兼容产物）。

重打包签名脚本 `tools/package_release.py` 依赖本机底包、keystore 与构建工具，仓库不包含底包与签名密钥，需按本机环境修改路径后使用。更详细的偏移推导、真机验证记录与调试日志格式见 `docs/开发报告_设置页扩展与补丁开关.md`。

## 调试日志

- 文件：`/sdcard/Android/data/com.ea.game.pvz2_app/files/settingsframework.log`
- 主要标签：`[PATCH]`、`[CARDCD]`、`[HP]`、`[HP][POS]`、`[HP][PAUSE]`、`[HP][HIDE]/[SHOW]`、`[RFL]`、`[RFL][CAM]`、`[RFL][PERF]`、`View Angle`、`H1 FINAL`/`DEFER FINAL`。
- 配置文件同目录：`lzt_view_angle.cfg`、`lzt_auto_pickup.cfg`、`lzt_i18n.cfg`。

## Credits / 上游

本仓库基于上游框架 [CongJian833/PvZ2-lzt-settings-framework](https://github.com/CongJian833/PvZ2-lzt-settings-framework) 开发，并整合了 ECLISE/ROW 9.8.1 v7a 适配补丁与本次功能扩展。原始游戏版权归 EA / PopCap 所有；本项目不提供游戏本体及资源。
