#pragma once

#include "PcmTypes.h"

#include <windows.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace ammod::audio_v2 {

// The endpoint-facing contract shared by every exclusive output sink.
//
// The type names still carry the "Wasapi" prefix because they are referenced
// from the hook DLL, the runtime and the coordinator, and because the lifecycle
// event values are already written into existing logs. The ASIO sink consumes
// exactly the same contract, so the names are kept stable rather than renamed.

// A decoder-side queue can be temporarily empty while Apple waits for a
// lossless network segment. This is a recoverable wait, not a format or
// endpoint failure. The sink stops its exclusive client without acquiring
// another endpoint buffer, keeps native output suppressed, and resumes the
// same generation only after a complete P0 buffer is available.
inline constexpr HRESULT kAudioSourceWouldBlock = static_cast<HRESULT>(0x88770001L);

class IIntegerPcmSource {
public:
    virtual ~IIntegerPcmSource() = default;

    // A sink must not acquire an endpoint buffer unless the source can fill
    // the complete period, or has reached an explicit end-of-stream tail.
    // This keeps a network wait from becoming fabricated output samples.
    virtual bool CanProvide(std::uint32_t capacityFrames) const noexcept {
        return capacityFrames != 0;
    }

    // Approximate number of source frames that can be consumed immediately.
    // This is diagnostic only; the sink never drives the Apple graph from the
    // endpoint render thread.
    virtual std::size_t AvailableFrames() const noexcept { return SIZE_MAX; }

    // The sink always asks for a complete endpoint buffer. A source may return
    // fewer frames only when endOfStream is true. It may return
    // kAudioSourceWouldBlock when Apple is waiting for the next lossless
    // segment; the sink keeps the generation alive in that case.
    //
    // destination receives interleaved, MSB-aligned 32-bit signed samples: the
    // value is left-justified so that a 16-bit source occupies the top 16 bits
    // and a 24-bit source the top 24 bits. That layout maps directly onto the
    // ASIO 32-bit aligned sample types without an extra conversion.
    virtual HRESULT Fill(std::int32_t* destination,
                         std::uint32_t capacityFrames,
                         std::uint32_t& writtenFrames,
                         bool& endOfStream) noexcept = 0;

};

// Lifecycle notifications are optional and diagnostic-only.  They are invoked
// on the thread that performs the corresponding sink operation and carry the
// HRESULT observed at the operation boundary.  The production hook uses them
// to build a QPC ownership timeline; tests leave the callback unset.
enum class WasapiSinkLifecycleEvent : std::uint8_t {
    OpenEnter,
    EndpointReacquire,
    EndpointActivate,
    OpenExit,
    InitializeEnter,
    InitializeExit,
    StartEnter,
    StartExit,
    StopEnter,
    StopExit,
    CloseEnter,
    CloseExit,
    // ASIO output sink phases. Appended so the values above keep the meaning
    // they already have in existing logs. The ASIO sink reports the driver
    // load, the negotiated sample rate and the buffer create/dispose/start/stop
    // boundaries through the same callback.
    AsioDriverLoad,
    AsioBufferSize,
    AsioSampleRate,
    AsioBuffersCreated,
    AsioStarted,
    AsioStopped,
    AsioBuffersDisposed,
};

using WasapiSinkLifecycleCallback = void (*)(
    void* context, WasapiSinkLifecycleEvent event, HRESULT result) noexcept;

// Optional free-form diagnostics. Unlike the lifecycle callback, this one
// carries a formatted string so values that do not fit an HRESULT (negotiated
// sample rate, buffer size, driver name, sample type) stay readable in the log.
// It is only ever invoked from non-real-time paths: Open, Start, Stop and
// Close. It is never called from the ASIO bufferSwitch callback.
using SinkDetailCallback = void (*)(void* context, const wchar_t* text) noexcept;

struct WasapiSinkConfig final {
    PcmFormat format{};
    std::array<PcmFormat, kMaxFormatCandidates> formatCandidates{};
    std::uint32_t formatCandidateCount{};
    std::wstring endpointId;
    std::uint32_t periodFrames{};
    std::uint32_t alignmentRetries{2};
    // Non-owning producer notification. The coordinator owns this handle and
    // keeps it valid until the sink has stopped and closed.
    HANDLE sourceReadyEvent{};
    void* lifecycleContext{};
    WasapiSinkLifecycleCallback onLifecycle{};
    // Free-form diagnostic sink. Non-real-time paths only.
    void* detailContext{};
    SinkDetailCallback onDetail{};
};

struct WasapiSinkStats final {
    std::uint64_t submittedFrames{};
    std::uint64_t submittedBuffers{};
    std::uint64_t controlledSilenceFrames{};
    std::uint64_t sourceWaits{};
    std::uint64_t underruns{};
    std::uint64_t getBufferFailures{};
    std::uint64_t releaseBufferFailures{};
    HRESULT lastError{S_OK};
};

enum class WasapiSinkState : std::uint8_t {
    Closed,
    Open,
    Running,
    Faulted,
};

} // namespace ammod::audio_v2
