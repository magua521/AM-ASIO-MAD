#pragma once

#include "AsioDriverApi.h"
#include "SinkContract.h"

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace ammod::audio_v2 {

// Native ASIO exclusive output sink targeting Merging Audio Device (MAD) on top
// of the AMExclusive 1.9 audio_v2 coordinator contract.
class AsioExclusiveSink final {
public:
    AsioExclusiveSink() noexcept = default;
    ~AsioExclusiveSink();

    AsioExclusiveSink(const AsioExclusiveSink&) = delete;
    AsioExclusiveSink& operator=(const AsioExclusiveSink&) = delete;

    // Loads the ASIO driver, negotiates the sample rate, chooses a buffer size
    // and creates driver buffers. Leaves the transport stopped.
    HRESULT Open(const WasapiSinkConfig& config) noexcept;
    // Starts the ASIO transport. Buffers must already be created by Open.
    HRESULT Start(IIntegerPcmSource& source) noexcept;
    // Pauses transport while keeping the driver and buffers alive for resume.
    void Pause() noexcept;
    // Stops transport while keeping the driver and buffers alive.
    void Stop() noexcept;
    // Stops transport, disposes driver buffers and releases the driver.
    void Close() noexcept;

    WasapiSinkState State() const noexcept { return state_.load(std::memory_order_acquire); }
    WasapiSinkStats Stats() const noexcept;
    const PcmFormat& Format() const noexcept { return config_.format; }
    std::uint32_t BufferFrames() const noexcept { return bufferFrames_; }
    bool WaitingForSource() const noexcept {
        return waitingForSource_.load(std::memory_order_acquire);
    }
    bool EndOfStreamSubmitted() const noexcept {
        return endOfStreamSubmitted_.load(std::memory_order_acquire);
    }
    bool EndOfStreamComplete() const noexcept {
        return endOfStreamComplete_.load(std::memory_order_acquire);
    }
    void SetResumeBlocked(bool blocked) noexcept;

    std::uint32_t AppliedSampleRate() const noexcept {
        return appliedSampleRate_.load(std::memory_order_acquire);
    }
    long DriverSampleType() const noexcept { return driverSampleType_; }

private:
    enum class SampleMode : std::uint8_t {
        Int32Aligned,
        Int24Packed,
        Int16Packed,
    };

    static void BufferSwitchThunk(long bufferIndex, asio::ASIOBool directProcess) noexcept;
    static void SampleRateChangedThunk(asio::ASIOSampleRate rate) noexcept;
    static long AsioMessageThunk(long selector, long value, void* message, double* opt) noexcept;
    static asio::ASIOTime* BufferSwitchTimeInfoThunk(asio::ASIOTime* params, long bufferIndex,
                                                     asio::ASIOBool directProcess) noexcept;

    // Real-time path. Must not allocate, lock, block or log.
    void FillBuffer(long bufferIndex) noexcept;
    void WriteSilence(long bufferIndex) noexcept;

    HRESULT LoadDriver() noexcept;
    HRESULT ApplySampleRate() noexcept;
    HRESULT TrySetDriverRate(std::uint32_t requested) noexcept;
    HRESULT CreateDriverBuffers() noexcept;
    bool ResolveSampleMode(std::uint16_t sourceBits) noexcept;
    void NotifyLifecycle(WasapiSinkLifecycleEvent event, HRESULT result) noexcept;
    void NotifyDetail(const std::wstring& text) noexcept;
    void RecordError(HRESULT error) noexcept;
    void ReleaseDriver() noexcept;

    WasapiSinkConfig config_{};
    asio::IASIO* driver_{};
    asio::ASIOCallbacks callbacks_{};
    asio::ASIOBufferInfo bufferInfos_[kSupportedChannels]{};
    std::vector<std::int32_t> interleaved_;
    SampleMode sampleMode_{SampleMode::Int32Aligned};
    std::uint32_t sampleBytes_{4};
    std::uint32_t bufferFrames_{};
    long driverSampleType_{asio::ASIOSTInt32LSB};
    std::atomic<std::uint32_t> appliedSampleRate_{};
    bool comInitialized_{};
    bool buffersCreated_{};
    std::atomic<bool> silencePrimePending_{};

    IIntegerPcmSource* source_{};
    std::atomic<bool> running_{};
    std::atomic<bool> resumeBlocked_{};
    std::atomic<bool> waitingForSource_{};
    std::atomic<bool> endOfStreamSubmitted_{};
    std::atomic<bool> endOfStreamComplete_{};
    std::atomic<std::uint32_t> eosDrainCallbacksRemaining_{};

    std::atomic<WasapiSinkState> state_{WasapiSinkState::Closed};
    std::atomic<std::uint64_t> submittedFrames_{};
    std::atomic<std::uint64_t> submittedBuffers_{};
    std::atomic<std::uint64_t> controlledSilenceFrames_{};
    std::atomic<std::uint64_t> sourceWaits_{};
    std::atomic<std::uint64_t> underruns_{};
    std::atomic<std::uint64_t> getBufferFailures_{};
    std::atomic<std::uint64_t> releaseBufferFailures_{};
    std::atomic<std::uint64_t> clientStarts_{};
    std::atomic<LONG> lastError_{S_OK};
};

} // namespace ammod::audio_v2
