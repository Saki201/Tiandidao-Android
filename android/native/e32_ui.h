#pragma once

#include "e32_loader.h"

#include <stdint.h>
#include <string>

namespace tiandidao_e32 {

// 在 Image::seal 之前安装。仅高分辨率时桥接已经核实的屏幕空间 2D 绘制入口。
bool install_ui(Image &image, uint32_t width, uint32_t height, std::string *error);

// 原引擎构造结束后，传入 read32(engine + 152) 的独立屏幕空间绘制上下文。
void bind_ui_screen(void *screen);

// 在原引擎析构完成后、原镜像卸载之前调用，释放只读可执行的原函数跳板。
void stop_ui();

} // namespace tiandidao_e32
