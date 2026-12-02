#pragma once

#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_core/juce_core.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

namespace fable::seq {

// Lock-free, real-time-safe stereo 24-bit WAV recorder for SQ-4.
//
// Audio thread (push):
//   - Zero allocations, zero locks, zero syscalls.
//   - Single relaxed atomic load when idle.
//   - Dekker handshake with stop() guarantees push() never touches the ring
//     buffer concurrently with stop()/reset().
//
// Background writer thread (juce::Thread):
//   - Drains the preallocated ring buffer in 4096-frame chunks into a 24-bit
//     stereo WavAudioFormat writer, flushing and closing the WAV header on stop.
class AudioRecorder final : private juce::Thread {
public:
    struct Result {
        juce::File file;
        std::uint64_t frames = 0;
        std::uint64_t droppedFrames = 0;
        double sampleRate = 0.0;
        bool ok = false;
    };

    // 262,144 stereo float frames (~2.0 MB) ≈ 5.46 s @ 48 kHz / 2.73 s @ 96 kHz.
    static constexpr int kRingFrames = 262144;
    static constexpr int kChunkFrames = 4096;

    AudioRecorder()
        : juce::Thread("SQ-4 Audio Recorder"),
          fifo_(kRingFrames),
          ringL_((size_t)kRingFrames, 0.0f),
          ringR_((size_t)kRingFrames, 0.0f) {}

    ~AudioRecorder() override {
        stop();
    }

    // Message thread: opens targetFile for 24-bit stereo WAV writing and arms
    // recording. Returns false if the file cannot be opened.
    bool start(const juce::File& targetFile, double sampleRate) {
        if (state_.load(std::memory_order_acquire) != (std::uint32_t)State::Idle)
            stop();

        if (!std::isfinite(sampleRate) || sampleRate <= 0.0)
            return false;

        if (targetFile == juce::File{})
            return false;

        const auto parent = targetFile.getParentDirectory();
        if (parent != juce::File{} && !parent.exists())
            parent.createDirectory();

        if (targetFile.existsAsFile() && !targetFile.deleteFile())
            return false;

        std::unique_ptr<juce::FileOutputStream> stream(targetFile.createOutputStream());
        if (!stream || !stream->openedOk())
            return false;

        juce::WavAudioFormat wav;
        std::unique_ptr<juce::AudioFormatWriter> writer(
            wav.createWriterFor(stream.get(), sampleRate, 2u, 24, {}, 0));
        if (!writer)
            return false;
        stream.release(); // writer now owns the stream

        fifo_.reset();
        recordedFrames_.store(0, std::memory_order_relaxed);
        droppedFrames_.store(0, std::memory_order_relaxed);
        writeError_.store(false, std::memory_order_relaxed);
        sampleRate_.store(sampleRate, std::memory_order_relaxed);
        file_ = targetFile;
        writer_ = std::move(writer);

        startThread(juce::Thread::Priority::normal);
        state_.store((std::uint32_t)State::Recording, std::memory_order_seq_cst);
        return true;
    }

    // Audio thread: wait-free, allocation-free, syscall-free stereo capture.
    void push(const float* left, const float* right, int numFrames) noexcept {
        if (numFrames <= 0 || left == nullptr || right == nullptr)
            return;
        if (state_.load(std::memory_order_relaxed) != (std::uint32_t)State::Recording)
            return;

        pushDepth_.fetch_add(1, std::memory_order_seq_cst);
        if (state_.load(std::memory_order_seq_cst) == (std::uint32_t)State::Recording) {
            const int freeSpace = fifo_.getFreeSpace();
            const int toWrite = numFrames < freeSpace ? numFrames : freeSpace;
            if (toWrite < numFrames)
                droppedFrames_.fetch_add((std::uint64_t)(numFrames - toWrite), std::memory_order_relaxed);

            if (toWrite > 0) {
                const auto scope = fifo_.write(toWrite);
                if (scope.blockSize1 > 0) {
                    std::memcpy(ringL_.data() + scope.startIndex1, left,
                                (size_t)scope.blockSize1 * sizeof(float));
                    std::memcpy(ringR_.data() + scope.startIndex1, right,
                                (size_t)scope.blockSize1 * sizeof(float));
                }
                if (scope.blockSize2 > 0) {
                    std::memcpy(ringL_.data() + scope.startIndex2, left + scope.blockSize1,
                                (size_t)scope.blockSize2 * sizeof(float));
                    std::memcpy(ringR_.data() + scope.startIndex2, right + scope.blockSize1,
                                (size_t)scope.blockSize2 * sizeof(float));
                }
                recordedFrames_.fetch_add((std::uint64_t)toWrite, std::memory_order_relaxed);
            }
        }
        pushDepth_.fetch_sub(1, std::memory_order_release);
    }

    // Message thread: stops recording, flushes remaining ring samples, closes
    // the WAV header cleanly, and returns the finalized file metadata.
    Result stop() {
        Result result;
        if (state_.load(std::memory_order_acquire) == (std::uint32_t)State::Idle)
            return result;

        state_.store((std::uint32_t)State::Stopping, std::memory_order_seq_cst);
        for (int i = 0; i < 10000 && pushDepth_.load(std::memory_order_seq_cst) > 0; ++i)
            std::this_thread::yield();

        signalThreadShouldExit();
        notify();
        waitForThreadToExit(5000);

        // Fallback flush if the thread was never scheduled.
        while (drainOnce()) {}
        if (writer_) {
            writer_->flush();
            writer_.reset();
        }

        result.file = file_;
        result.frames = recordedFrames_.load(std::memory_order_acquire);
        result.droppedFrames = droppedFrames_.load(std::memory_order_acquire);
        result.sampleRate = sampleRate_.load(std::memory_order_relaxed);
        result.ok = !writeError_.load(std::memory_order_acquire) && result.file.existsAsFile();

        file_ = juce::File{};
        state_.store((std::uint32_t)State::Idle, std::memory_order_release);
        return result;
    }

    bool isRecording() const noexcept {
        return state_.load(std::memory_order_acquire) == (std::uint32_t)State::Recording;
    }

    std::uint64_t recordedFrames() const noexcept {
        return recordedFrames_.load(std::memory_order_relaxed);
    }

    double recordedSeconds() const noexcept {
        const double sr = sampleRate_.load(std::memory_order_relaxed);
        return sr > 0.0 ? (double)recordedFrames_.load(std::memory_order_relaxed) / sr : 0.0;
    }

    std::uint64_t droppedFrames() const noexcept {
        return droppedFrames_.load(std::memory_order_relaxed);
    }

    bool hasWriteError() const noexcept {
        return writeError_.load(std::memory_order_relaxed);
    }

private:
    enum class State : std::uint32_t { Idle = 0, Recording = 1, Stopping = 2 };

    static_assert(std::atomic<std::uint32_t>::is_always_lock_free, "recorder state atomic must be lock-free");
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free, "recorder frame counter atomic must be lock-free");
    static_assert(std::atomic<double>::is_always_lock_free, "recorder sampleRate atomic must be lock-free");
    static_assert(std::atomic<bool>::is_always_lock_free, "recorder error flag atomic must be lock-free");

    bool drainOnce() {
        const int ready = fifo_.getNumReady();
        if (ready <= 0)
            return false;

        const int count = ready < kChunkFrames ? ready : kChunkFrames;
        const auto scope = fifo_.read(count);
        if (scope.blockSize1 > 0) {
            std::memcpy(chunkL_.data(), ringL_.data() + scope.startIndex1,
                        (size_t)scope.blockSize1 * sizeof(float));
            std::memcpy(chunkR_.data(), ringR_.data() + scope.startIndex1,
                        (size_t)scope.blockSize1 * sizeof(float));
        }
        if (scope.blockSize2 > 0) {
            std::memcpy(chunkL_.data() + scope.blockSize1, ringL_.data() + scope.startIndex2,
                        (size_t)scope.blockSize2 * sizeof(float));
            std::memcpy(chunkR_.data() + scope.blockSize1, ringR_.data() + scope.startIndex2,
                        (size_t)scope.blockSize2 * sizeof(float));
        }

        for (int i = 0; i < count; ++i) {
            if (!std::isfinite(chunkL_[(size_t)i])) chunkL_[(size_t)i] = 0.0f;
            if (!std::isfinite(chunkR_[(size_t)i])) chunkR_[(size_t)i] = 0.0f;
        }

        if (writer_) {
            const float* channels[2] { chunkL_.data(), chunkR_.data() };
            if (!writer_->writeFromFloatArrays(channels, 2, count))
                writeError_.store(true, std::memory_order_relaxed);
        }
        return true;
    }

    void run() override {
        while (!threadShouldExit()) {
            if (!drainOnce())
                wait(10);
        }
        while (drainOnce()) {}
        if (writer_) {
            writer_->flush();
            writer_.reset();
        }
    }

    juce::AbstractFifo fifo_;
    std::vector<float> ringL_, ringR_;
    std::array<float, kChunkFrames> chunkL_ {};
    std::array<float, kChunkFrames> chunkR_ {};

    std::atomic<std::uint32_t> state_ { (std::uint32_t)State::Idle };
    std::atomic<std::uint32_t> pushDepth_ { 0 };
    std::atomic<std::uint64_t> recordedFrames_ { 0 };
    std::atomic<std::uint64_t> droppedFrames_ { 0 };
    std::atomic<double> sampleRate_ { 48000.0 };
    std::atomic<bool> writeError_ { false };

    juce::File file_;
    std::unique_ptr<juce::AudioFormatWriter> writer_;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(AudioRecorder)
};

} // namespace fable::seq
