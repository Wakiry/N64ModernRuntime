#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"
#include <cassert>
#include <chrono>
#include <deque>
#include <mutex>

static uint32_t sample_rate = 48000;

static ultramodern::audio_callbacks_t audio_callbacks;

// AI DMA FIFO model. On console the AI holds two buffers (the playing one and the next one): AI_STATUS
// reports FULL (bit 31) when both slots are used and BUSY (bit 30) when one is, and an AI interrupt is
// raised each time a buffer starts playing. Here a buffer leaves the FIFO once the host audio backend has
// consumed all of its bytes, i.e. its end offset in the stream of queued bytes has been passed.
namespace {
    struct AiFifoEntry {
        uint64_t end_offset; // Cumulative byte offset of the end of this buffer in the queued stream.
        uint32_t byte_count;
    };

    std::mutex ai_fifo_mutex;
    std::deque<AiFifoEntry> ai_fifo;
    uint64_t ai_total_queued_bytes = 0;
    // Time at which the buffer at the head of the FIFO started playing.
    std::chrono::steady_clock::time_point ai_head_start;

    // Nominal playback duration of a buffer (stereo s16 frames at the current sample rate).
    std::chrono::nanoseconds ai_buffer_duration(uint32_t byte_count);

    // Must be called with ai_fifo_mutex held. Returns the number of buffers that started playing.
    uint32_t ai_fifo_pop_finished(std::chrono::steady_clock::time_point now);
}

void ultramodern::set_audio_callbacks(const ultramodern::audio_callbacks_t& callbacks) {
    audio_callbacks = callbacks;
}

void ultramodern::init_audio() {
    // Pick an initial dummy sample rate; this will be set by the game later to the true sample rate.
    set_audio_frequency(48000);
}

void ultramodern::set_audio_frequency(uint32_t freq) {
    if (audio_callbacks.set_frequency) {
        audio_callbacks.set_frequency(freq);
    }
    sample_rate = freq;
}

void ultramodern::queue_audio_buffer(RDRAM_ARG PTR(int16_t) audio_data_, uint32_t byte_count) {
    // Ensure that the byte count is an integer multiple of samples.
    assert((byte_count & 1) == 0);

    // Calculate the number of samples from the number of bytes.
    uint32_t sample_count = byte_count / sizeof(int16_t);

    uint32_t started = 0;
    {
        std::lock_guard lock{ ai_fifo_mutex };
        auto now = std::chrono::steady_clock::now();
        // Retire the buffers the host has already consumed before adding the new one.
        started += ai_fifo_pop_finished(now);

        // Queue the swapped audio data.
        if (sample_count > 0 && audio_callbacks.queue_samples) {
            audio_callbacks.queue_samples(TO_PTR(int16_t, audio_data_), sample_count);
        }

        if (byte_count > 0) {
            ai_total_queued_bytes += byte_count;
            ai_fifo.push_back(AiFifoEntry{ ai_total_queued_bytes, byte_count });
            // A buffer queued into an empty FIFO starts playing immediately, which raises an AI interrupt.
            if (ai_fifo.size() == 1) {
                ai_head_start = now;
                started++;
            }
        }
    }

    for (uint32_t i = 0; i < started; i++) {
        ultramodern::send_ai_message();
    }
}

namespace {
    std::chrono::nanoseconds ai_buffer_duration(uint32_t byte_count) {
        uint32_t rate = sample_rate != 0 ? sample_rate : 48000;
        uint64_t frames = byte_count / (2 * sizeof(int16_t));
        return std::chrono::nanoseconds{ frames * 1000000000ULL / rate };
    }

    uint32_t ai_fifo_pop_finished(std::chrono::steady_clock::time_point now) {
        if (ai_fifo.empty()) {
            return 0;
        }

        // Bytes the host has consumed so far (handed to the audio device).
        uint64_t consumed;
        // Minimum time a buffer stays at the head of the FIFO, as a fraction of its nominal duration.
        // With a host backend this is only a safety net (half the duration) against a backend that drops
        // or instantly drains its queue (no audio device), which would otherwise let the game produce audio
        // without any limit. Without a backend the FIFO is paced by the nominal duration alone.
        uint32_t min_duration_percent;
        if (audio_callbacks.get_frames_remaining != nullptr) {
            uint64_t remaining = uint64_t{ audio_callbacks.get_frames_remaining() } * 2 * sizeof(int16_t);
            consumed = remaining >= ai_total_queued_bytes ? 0 : ai_total_queued_bytes - remaining;
            min_duration_percent = 50;
        }
        else {
            consumed = ai_total_queued_bytes;
            min_duration_percent = 100;
        }

        uint32_t started = 0;
        while (!ai_fifo.empty()) {
            const AiFifoEntry& head = ai_fifo.front();
            if (consumed < head.end_offset) {
                break;
            }
            if (now - ai_head_start < ai_buffer_duration(head.byte_count) * min_duration_percent / 100) {
                break;
            }
            ai_fifo.pop_front();
            if (!ai_fifo.empty()) {
                // The next buffer starts playing: AI interrupt.
                ai_head_start = now;
                started++;
            }
        }
        return started;
    }
}

void ultramodern::update_ai_fifo() {
    uint32_t started;
    {
        std::lock_guard lock{ ai_fifo_mutex };
        started = ai_fifo_pop_finished(std::chrono::steady_clock::now());
    }
    for (uint32_t i = 0; i < started; i++) {
        ultramodern::send_ai_message();
    }
}

#define AI_STATUS_FIFO_FULL 0x80000000u
#define AI_STATUS_DMA_BUSY  0x40000000u

uint32_t ultramodern::get_ai_status() {
    ultramodern::update_ai_fifo();
    std::lock_guard lock{ ai_fifo_mutex };
    uint32_t status = 0;
    if (ai_fifo.size() >= 2) {
        status |= AI_STATUS_FIFO_FULL;
    }
    if (!ai_fifo.empty()) {
        status |= AI_STATUS_DMA_BUSY;
    }
    return status;
}

// For SDL2
//uint32_t buffer_offset_frames = 1;
// For Godot
float buffer_offset_frames = 0.5f;

// If there's ever any audio popping, check here first. Some games are very sensitive to
// the remaining sample count and reporting a number that's too high here can lead to issues.
// Reporting a number that's too low can lead to audio lag in some games.
uint32_t ultramodern::get_remaining_audio_bytes() {
    // Get the number of remaining buffered audio bytes.
    uint32_t buffered_byte_count;
    if (audio_callbacks.get_frames_remaining != nullptr) {
        buffered_byte_count = audio_callbacks.get_frames_remaining() * 2 * sizeof(int16_t);
    }
    else {
        buffered_byte_count = 100;
    }
    // Adjust the reported count to be some number of refreshes in the future, which helps ensure that
    // there are enough samples even if the audio thread experiences a small amount of lag. This prevents
    // audio popping on games that use the buffered audio byte count to determine how many samples
    // to generate.
    uint32_t samples_per_vi = (sample_rate / ultramodern::get_native_vi_rate());
    if (buffered_byte_count > static_cast<uint32_t>(buffer_offset_frames * sizeof(int16_t) * samples_per_vi)) {
        buffered_byte_count -= static_cast<uint32_t>(buffer_offset_frames * sizeof(int16_t) * samples_per_vi);
    }
    else {
        buffered_byte_count = 0;
    }
    return buffered_byte_count;
}
