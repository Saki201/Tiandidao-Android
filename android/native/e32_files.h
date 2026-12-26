#pragma once

#include <stdint.h>

// 根目录必须是已经存在的应用私有数据目录。切换根目录会关闭旧会话及文件。
bool e32_set_file_root(const char *path);
void e32_reset_files();

// 与 E32 ImportResolver 使用相同签名，解析已实现的 efsrv 和 AVKON 路径导出。
uintptr_t e32_file_symbol(const char *library, uint16_t ordinal, void *context);

// 供 euser RHandleBase::Close 转交已由 RFs::Connect 建立的文件服务器会话。
// 对本模块不认识的对象返回 false，由调用方继续处理或显式中止。
bool e32_close_file_handle(void *object);
