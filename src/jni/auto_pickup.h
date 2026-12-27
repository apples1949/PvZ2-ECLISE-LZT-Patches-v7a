// ============================================================
// auto_pickup — 自动拾取（移植自 Shuttle 的 AutomaticCollection）
//
// 仅在游戏自身刷新掉落物（Collectable 基类虚方法 Update）时附加动作：
// 调用与左键点击相同的 Collectable 虚方法（vtable slot 51），不模拟屏幕触摸、
// 不改写掉落表。游戏已安排自动收集动画的掉落物（flags bit7）完全交给游戏。
// 显式跳过 CollectableSunBomb（阳光炸弹），不触发其爆炸机制。
// ============================================================
#ifndef LZT_AUTO_PICKUP_H
#define LZT_AUTO_PICKUP_H

namespace lzt_auto_pickup {

// 登记 engine_ready 回调并安装 Collectable Update 基类入口 hook（幂等）。
void init();

// 开关可在任意时刻调用；设置页持久化键 LztAutoPickup。
void set_enabled(bool on);
bool enabled();
// 读取持久化开关：优先框架自有文件（不依赖先打开设置页），否则回退游戏配置键。
bool read_saved_setting();
// 拾取延迟（生成后等待毫秒）：0.5s 默认，可选 1s / 1.5s / 2s；持久化键 LztAutoPickupDelay*。
void set_delay_ms(int ms);
int delay_ms();
int read_saved_delay_ms();

} // namespace lzt_auto_pickup

#endif // LZT_AUTO_PICKUP_H
