#pragma once

#include "e32_loader.h"

namespace tiandidao_e32 {

// 试验构建定义 TIANDIDAO_E32_WORLD_SAMPLING_EXPERIMENT=1，在 Image::seal 前安装。
// 可另定义 TIANDIDAO_E32_WORLD_SAMPLING_VERIFY_DEPTH=1，离线核对原函数写入范围与深度。
// 单独对照插值误差时，可用 TIANDIDAO_E32_WORLD_SAMPLING_CHUNK_PIXELS=4 覆盖默认八像素间距。
bool install_world_sampling(Image &image, uint32_t width, uint32_t height, std::string *error);

// 在游戏运行线程切换，用于离线探针快进到需要对照的场景。
void set_world_sampling_enabled(bool enabled);

// 深度核验构建必须实际核验过像素，且不能发生深度、覆盖或参考内存回退。
bool world_sampling_verification_passed();

// 安装方在原引擎析构后、卸载镜像前调用，可重复清理。
void stop_world_sampling();

} // namespace tiandidao_e32
