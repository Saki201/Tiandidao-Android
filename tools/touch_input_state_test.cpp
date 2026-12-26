#include "../android/native/touch_input_state.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>

namespace {

constexpr size_t kScanCount = 128;
constexpr int kFirst = 30;
constexpr int kSecond = 31;

void expect_keys(tiandidao::TouchInputState<kScanCount> &input, bool first, bool second) {
    input.finish_frame();
    bool real[kScanCount] = {};
    int count = 0;
    const bool *keyboard = input.keyboard(real, static_cast<int>(kScanCount), &count);
    assert(count == static_cast<int>(kScanCount));
    assert(keyboard[kFirst] == first);
    assert(keyboard[kSecond] == second);
}

void test_atomic_combo_and_shared_owner_release() {
    tiandidao::TouchInputState<kScanCount> input;
    const int combo[] = {kFirst, kSecond};
    input.apply(combo, 2, nullptr, 0);
    expect_keys(input, true, true);

    // 普通键也持有第二键时，组合键释放只释放独占的第一键。
    const int first_release[] = {kFirst};
    input.apply(nullptr, 0, first_release, 1);
    expect_keys(input, false, true);

    // 最后一个拥有者释放第二键后，原生状态才将它抬起。
    const int second_release[] = {kSecond};
    input.apply(nullptr, 0, second_release, 1);
    expect_keys(input, false, false);
}

void test_quick_tap_survives_until_sampled() {
    tiandidao::TouchInputState<kScanCount> input;
    const int tap[] = {kFirst, kSecond};
    input.apply(tap, 2, nullptr, 0);
    input.apply(nullptr, 0, tap, 2);

    expect_keys(input, true, true);
    input.finish_frame();
    expect_keys(input, false, false);
}

void test_quick_combo_after_single_key_is_replayed_together() {
    tiandidao::TouchInputState<kScanCount> input;
    const int first[] = {kFirst};
    const int combo[] = {kFirst, kSecond};
    input.apply(first, 1, nullptr, 0);
    expect_keys(input, true, false);
    input.apply(nullptr, 0, first, 1);
    input.apply(combo, 2, nullptr, 0);
    input.apply(nullptr, 0, combo, 2);
    expect_keys(input, false, false);
    expect_keys(input, true, true);
    expect_keys(input, false, false);
}

void test_repeated_taps_and_invalid_codes() {
    tiandidao::TouchInputState<kScanCount> input;
    const int combo[] = {kFirst, kSecond};
    for (int index = 0; index < 2; ++index) {
        input.apply(combo, 2, nullptr, 0);
        input.apply(nullptr, 0, combo, 2);
    }
    expect_keys(input, true, true);
    expect_keys(input, false, false);
    expect_keys(input, true, true);
    expect_keys(input, false, false);

    const int invalid[] = {-1, 0, 128, 10000};
    input.apply(invalid, 4, nullptr, 0);
    expect_keys(input, false, false);
}

void test_overflow_reaches_latest_state_within_four_frames() {
    tiandidao::TouchInputState<kScanCount> input;
    const int combo[] = {kFirst, kSecond};
    for (int index = 0; index < 100; ++index) {
        input.apply(combo, 2, nullptr, 0);
        input.apply(nullptr, 0, combo, 2);
    }
    for (int frame = 0; frame < 4; ++frame) {
        input.finish_frame();
        int count = 0;
        const bool *keys = input.keyboard(nullptr, 0, &count);
        assert(keys[kFirst] == keys[kSecond]);
    }
    expect_keys(input, false, false);
}

void test_snapshot_is_fixed_until_end_of_frame() {
    tiandidao::TouchInputState<kScanCount> input;
    const int combo[] = {kFirst, kSecond};
    input.apply(combo, 2, nullptr, 0);
    expect_keys(input, true, true);
    input.apply(nullptr, 0, combo, 2);
    int count = 0;
    const bool *same_frame = input.keyboard(nullptr, 0, &count);
    assert(same_frame[kFirst] && same_frame[kSecond]);
    expect_keys(input, false, false);
}

void test_overlapping_edges_are_press_wins_without_phantom_tap() {
    tiandidao::TouchInputState<kScanCount> input;
    const int held[] = {kFirst};
    input.apply(held, 1, nullptr, 0);
    expect_keys(input, true, false);

    // Batch 规范先处理释放，再处理按下。重叠扫描码按按下状态保留，不制造额外短按。
    input.apply(held, 1, held, 1);
    expect_keys(input, true, false);

    input.apply(nullptr, 0, held, 1);
    expect_keys(input, false, false);
}

void test_cancel_clears_every_pending_and_held_key() {
    tiandidao::TouchInputState<kScanCount> input;
    const int combo[] = {kFirst, kSecond};
    input.apply(combo, 2, nullptr, 0);
    input.clear();
    expect_keys(input, false, false);
    input.finish_frame();
    expect_keys(input, false, false);
}

void test_cancel_also_invalidates_current_frame() {
    tiandidao::TouchInputState<kScanCount> input;
    const int combo[] = {kFirst, kSecond};
    input.apply(combo, 2, nullptr, 0);
    expect_keys(input, true, true);
    input.clear();
    int count = 0;
    const bool *keys = input.keyboard(nullptr, 0, &count);
    assert(!keys[kFirst] && !keys[kSecond]);
}

void test_concurrent_snapshots_never_see_half_combo() {
    tiandidao::TouchInputState<kScanCount> input;
    const int combo[] = {kFirst, kSecond};
    std::atomic<bool> done{false};
    std::atomic<bool> inconsistent{false};

    std::thread writer([&] {
        for (int index = 0; index < 100000; ++index) {
            input.apply(combo, 2, nullptr, 0);
            input.apply(nullptr, 0, combo, 2);
        }
        done.store(true, std::memory_order_release);
    });

    bool real[kScanCount] = {};
    while (!done.load(std::memory_order_acquire)) {
        int count = 0;
        const bool *keyboard = input.keyboard(real, static_cast<int>(kScanCount), &count);
        if (keyboard[kFirst] != keyboard[kSecond]) inconsistent.store(true, std::memory_order_relaxed);
        input.finish_frame();
    }
    writer.join();
    assert(!inconsistent.load());
}

} // namespace

int main() {
    test_atomic_combo_and_shared_owner_release();
    test_quick_tap_survives_until_sampled();
    test_quick_combo_after_single_key_is_replayed_together();
    test_repeated_taps_and_invalid_codes();
    test_overflow_reaches_latest_state_within_four_frames();
    test_snapshot_is_fixed_until_end_of_frame();
    test_overlapping_edges_are_press_wins_without_phantom_tap();
    test_cancel_clears_every_pending_and_held_key();
    test_cancel_also_invalidates_current_frame();
    test_concurrent_snapshots_never_see_half_combo();
    std::puts("通过 10 组触控输入检查与 100000 次并发组合键切换");
}
