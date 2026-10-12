#pragma once

#include "AsioDriverApi.h"
#include "SinkContract.h"

#include <atomic>
#include <cstdint>
#include <vector>

namespace ammod::audio_v2 {

// Minimal RME-ASIO exclusive output sink for the project's already-captured
// Apple Music PCM.
//
// Unlike the WASAPI sink it replaces, this sink owns no render thread and no
// endpoint enumeration: the ASIO driver calls bufferSwitch on its own thread
// and the sink only fills the driver-owned double buffer. Sample-rate changes
// are expressed as a full Close/Open cycle (stop, disposeBuffers,
// setSampleRate, createBuffers, start), which is exactly the sequence the
// coordinator already performs when a new Apple converter appears.
class AsioExclusiveSink final {
public:
    AsioExclusiveSink() noexcept = default;
    ~AsioExclusiveSink();

    AsioExclusiveSink(const AsioExclusiveSink&) = delete;
    AsioExclusiveSink& operator=(const AsioExclusiveSink&) = delete;

    // Loads the driver, negotiates the sample rate, chooses a buffer size and
    // creates the driver buffers. Leaves the transport stopped.
    HRESULT Open(const WasapiSinkConfig& config) noexcept;
    // Starts the ASIO transport. Buffers must already be created by Open.
    HRESULT Start(IIntegerPcmSource& source) noexcept;
    // Stops the transport but keeps the driver and its buffers, so Start can
    // resume the same generation.
    void Stop() noexcept;
    // Stops, disposes the driver buffers and releases the driver.
    void Close() noexcept;

    WasapiSinkState State() const noexcept { return state_.load(std::memory_order_acquire); }
    WasapiSinkStats Stats() const noexcept;
    std::uint32_t BufferFrames() const noexcept { return bufferFrames_; }
    const PcmFormat& Format() const noexcept { return config_.format; }
    bool WaitingForSource() const noexcept {
        return waitingForSource_.load(std::memory_order_acquire);
    }
    bool EndOfStreamSubmitted() const noexcept {
        return endOfStreamSubmitted_.load(std::memory_order_acquire);
    }
    void SetResumeBlocked(bool blocked) noexcept;

    // Diagnostics: the sample rate the driver actually reports after the sink
    // applied the request, and the raw ASIO sample type it negotiated.
    std::uint32_t AppliedSampleRate() const noexcept {
        return appliedSampleRate_.load(std::memory_order_acquire);
    }
    long DriverSampleType() const noexcept { return driverSampleType_; }

private:
    enum class SampleMode : std::uint8_t {
        // 32-bit container, significant bits MSB-aligned. The canonical PCM
        // buffer can be copied straight into the driver buffer.
        Int32Aligned,
        // 24 significant bits packed into three bytes per sample.
        Int24Packed,
        // 16 significant bits packed into two bytes per sample.
        Int16Packed,
    };

    // ASIO callbacks are plain function pointers with no user context, so the
    // thunks resolve the single live sink through a file-scope pointer.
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

    IIntegerPcmSource* source_{};
    std::atomic<bool> running_{};
    std::atomic<bool> resumeBlocked_{};
    std::atomic<bool> waitingForSource_{};
    std::atomic<bool> endOfStreamSubmitted_{};

    std::atomic<WasapiSinkState> state_{WasapiSinkState::Closed};
    std::atomic<std::uint64_t> submittedFrames_{};
    std::atomic<std::uint64_t> submittedBuffers_{};
    std::atomic<std::uint64_t> controlledSilenceFrames_{};
    std::atomic<std::uint64_t> sourceWaits_{};
    std::atomic<std::uint64_t> underruns_{};
    std::atomic<std::uint64_t> getBufferFailures_{};
    std::atomic<std::uint64_t> releaseBufferFailures_{};
    std::atomic<LONG> lastError_{S_OK};
};

} // namespace ammod::audio_v2
