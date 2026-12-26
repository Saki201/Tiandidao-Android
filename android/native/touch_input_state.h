#pragma once

#include <array>
#include <cstddef>
#include <mutex>

namespace tiandidao {

template <size_t ScanCount>
class TouchInputState {
    using Keyboard = std::array<bool, ScanCount>;

public:
    void apply(const int *pressed, size_t pressed_count,
               const int *released, size_t released_count) {
        std::lock_guard<std::mutex> lock(mutex_);
        Keyboard next = physical_;
        // 批次先处理释放，再处理按下。同一个码同时出现时以按下为准。
        for (size_t index = 0; index < released_count; ++index) {
            const int scan = released[index];
            if (valid_scan(scan)) next[scan] = false;
        }
        bool new_press = false;
        for (size_t index = 0; index < pressed_count; ++index) {
            const int scan = pressed[index];
            if (!valid_scan(scan)) continue;
            new_press |= !physical_[scan];
            next[scan] = true;
        }
        if (next == physical_) return;
        physical_ = next;

        // 连续的纯释放只保留最后状态。短按的按下状态仍会完整地保留一帧。
        if (!new_press && queued_ && !last_has_press_) {
            transitions_[(head_ + queued_ - 1) % transitions_.size()] = next;
            return;
        }
        if (queued_ == transitions_.size()) {
            // 高频切换超过缓冲上限时直接追上物理状态，避免重放过时输入。
            queued_ = 0;
        }
        transitions_[(head_ + queued_) % transitions_.size()] = next;
        ++queued_;
        last_has_press_ = new_press;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        physical_.fill(false);
        queued_ = 0;
        last_has_press_ = false;
        snapshot_ready_ = false;
    }

    const bool *keyboard(const bool *real_keyboard, int real_count, int *count) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!snapshot_ready_) {
            const Keyboard &sample = queued_ ? transitions_[head_] : physical_;
            const size_t real_length = real_count > 0 ? static_cast<size_t>(real_count) : 0;
            for (size_t scan = 0; scan < ScanCount; ++scan) {
                merged_[scan] = sample[scan] || (real_keyboard && scan < real_length && real_keyboard[scan]);
            }
            if (queued_) {
                head_ = (head_ + 1) % transitions_.size();
                --queued_;
            }
            snapshot_ready_ = true;
        }
        if (count) *count = static_cast<int>(ScanCount);
        return merged_.data();
    }

    void finish_frame() {
        std::lock_guard<std::mutex> lock(mutex_);
        snapshot_ready_ = false;
    }

private:
    static bool valid_scan(int scan) { return scan > 0 && static_cast<size_t>(scan) < ScanCount; }

    std::mutex mutex_;
    Keyboard physical_{};
    Keyboard merged_{};
    std::array<Keyboard, 4> transitions_{};
    size_t head_ = 0;
    size_t queued_ = 0;
    bool last_has_press_ = false;
    bool snapshot_ready_ = false;
};

} // namespace tiandidao
