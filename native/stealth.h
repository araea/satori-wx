#pragma once
#include "vendor/cjson/cJSON.h"

// 痕迹自检与收敛。
//
// 模块本来就不用 ART hook，也不把名字写在宿主目录上；这里再加一层「宿主管得着的东西」：
//
//   * 所有模块线程用宿主里遍地都是的 JVM 线程池名字（/proc/<pid>/task/*/comm 可读）；
//   * 启动时清掉注入框架留在环境变量里的名字；
//   * 把自己 ELF 段里「可写又可执行」的映射降回 ELF 声明的权限（只减不增）；
//   * 随时扫描 /proc/self 与宿主 files/，把还能被宿主自己看见的痕迹列出来。
//
// 扫描结果在 /v1/internal/stealth 与 /v1/internal/status 的 "stealth" 段里。`clean` 为 true
// 表示：maps、线程名、环境变量、宿主 files/ 里都没有模块/注入框架的名字。它不做任何隐藏
// 内存或改写 /proc 的事——那种做法本身就是更明显的钩子。
namespace satori {

// data_dir 为空时只做环境清理与自身映射收敛，文件扫描跳过。
void StealthInit(const char *data_dir);

// 给新线程取一个宿主风格的名字并设置上去。
void StealthNameCurrentThread();

// 把 "stealth" 对象加进 object（status / capabilities 用）。
void StealthStatus(cJSON *object);

} // namespace satori
