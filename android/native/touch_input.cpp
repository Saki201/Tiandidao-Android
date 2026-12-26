#include "port.h"
#include "touch_input_state.h"

#include <array>
#include <jni.h>

namespace {

using InputState = tiandidao::TouchInputState<SDL_SCANCODE_COUNT>;
InputState input_state;

} // namespace

extern "C" JNIEXPORT void JNICALL
Java_org_tiandidao_android_GameActivity_touchKey(JNIEnv *, jclass, jint scan, jboolean down) {
    if (down) input_state.apply(&scan, 1, nullptr, 0);
    else input_state.apply(nullptr, 0, &scan, 1);
}

extern "C" JNIEXPORT void JNICALL
Java_org_tiandidao_android_GameActivity_touchKeys(JNIEnv *env, jclass,
                                                  jintArray pressed, jintArray released) {
    const jsize pressed_count = pressed ? env->GetArrayLength(pressed) : 0;
    const jsize released_count = released ? env->GetArrayLength(released) : 0;
    if (pressed_count > SDL_SCANCODE_COUNT || released_count > SDL_SCANCODE_COUNT) return;

    std::array<jint, SDL_SCANCODE_COUNT> pressed_scans;
    std::array<jint, SDL_SCANCODE_COUNT> released_scans;
    if (pressed_count) {
        env->GetIntArrayRegion(pressed, 0, pressed_count, pressed_scans.data());
        if (env->ExceptionCheck()) return;
    }
    if (released_count) {
        env->GetIntArrayRegion(released, 0, released_count, released_scans.data());
        if (env->ExceptionCheck()) return;
    }
    input_state.apply(pressed_scans.data(), static_cast<size_t>(pressed_count),
                      released_scans.data(), static_cast<size_t>(released_count));
}

extern "C" JNIEXPORT void JNICALL
Java_org_tiandidao_android_GameActivity_clearTouch(JNIEnv *, jclass) {
    input_state.clear();
}

// 每个渲染帧内全部动作查询共用一个输入快照。
// 短按会排队，直到低帧率游戏轮询到该键。
const bool *touch_keyboard(int *count) {
    int real_count = 0;
    const bool *real = SDL_GetKeyboardState(&real_count);
    return input_state.keyboard(real, real_count, count);
}

void touch_frame_finished() {
    input_state.finish_frame();
}
