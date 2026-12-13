#include "AsioExclusiveSink.h"

#include "../AudioErrors.h"
#include "../ProcessLifetime.h"

#include <objbase.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <new>
#include <string>

namespace ammod::audio_v2 {
namespace {

// ASIO callbacks carry no user context, so the single live sink is published
// here. The coordinator owns exactly one sink at a time.
std::atomic<AsioExclusiveSink*> g_activeSink{nullptr};

HRESULT HResultFromAsio(asio::ASIOError error) noexcept {
    return error == asio::ASE_OK ? S_OK : static_cast<HRESULT>(error);
}

std::uint32_t ChooseBufferSize(std::uint32_t requested, long minSize, long maxSize,
                               long granularity) noexcept {
    if (requested == 0) return 0;
    if (minSize > 0 && requested < static_cast<std::uint32_t>(minSize)) {
        requested = static_cast<std::uint32_t>(minSize);
    }
    if (maxSize > 0 && requested > static_cast<std::uint32_t>(maxSize)) {
        requested = static_cast<std::uint32_t>(maxSize);
    }
    if (granularity == -1) {
        std::uint32_t power = 1;
        while (power <= requested / 2u) power <<= 1u;
        requested = power;
    } else if (granularity > 1) {
        const auto multiple = static_cast<std::uint32_t>(granularity);
        requested = (requested / multiple) * multiple;
        if (requested == 0) requested = multiple;
    }
    if (minSize > 0 && requested < static_cast<std::uint32_t>(minSize)) {
        requested = static_cast<std::uint32_t>(minSize);
    }
    return requested;
}

} // namespace

AsioExclusiveSink::~AsioExclusiveSink() {
    Close();
}

HRESULT AsioExclusiveSink::Open(const WasapiSinkConfig& config) noexcept {
    Close();
    if (ammod::ProcessExiting()) return E_ABORT;
    config_ = config;
    NotifyLifecycle(WasapiSinkLifecycleEvent::OpenEnter, S_OK);

    submittedFrames_.store(0, std::memory_order_release);
    submittedBuffers_.store(0, std::memory_order_release);
    controlledSilenceFrames_.store(0, std::memory_order_release);
    sourceWaits_.store(0, std::memory_order_release);
    underruns_.store(0, std::memory_order_release);
    getBufferFailures_.store(0, std::memory_order_release);
    releaseBufferFailures_.store(0, std::memory_order_release);
    clientStarts_.store(0, std::memory_order_release);
    lastError_.store(S_OK, std::memory_order_release);
    waitingForSource_.store(false, std::memory_order_release);
    resumeBlocked_.store(false, std::memory_order_release);
    endOfStreamSubmitted_.store(false, std::memory_order_release);
    endOfStreamComplete_.store(false, std::memory_order_release);
    eosDrainCallbacksRemaining_.store(0, std::memory_order_release);
    silencePrimePending_.store(config_.primeWithSilence, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    appliedSampleRate_.store(0, std::memory_order_release);

    if (!IsValidFormat(config_.format)) {
        RecordError(E_INVALIDARG);
        NotifyLifecycle(WasapiSinkLifecycleEvent::OpenExit, E_INVALIDARG);
        return E_INVALIDARG;
    }

    HRESULT hr = LoadDriver();
    if (SUCCEEDED(hr)) hr = ApplySampleRate();
    if (SUCCEEDED(hr)) hr = CreateDriverBuffers();
    if (FAILED(hr)) {
        RecordError(hr);
        ReleaseDriver();
        NotifyLifecycle(WasapiSinkLifecycleEvent::OpenExit, hr);
        return hr;
    }

    state_.store(WasapiSinkState::Open, std::memory_order_release);
    NotifyLifecycle(WasapiSinkLifecycleEvent::OpenExit, S_OK);
    return S_OK;
}

HRESULT AsioExclusiveSink::LoadDriver() noexcept {
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(apartment)) {
        comInitialized_ = true;
    } else if (apartment != RPC_E_CHANGED_MODE) {
        NotifyLifecycle(WasapiSinkLifecycleEvent::AsioDriverLoad, apartment);
        return apartment;
    }

    asio::IASIO* driver = nullptr;
    HRESULT hr = CoCreateInstance(asio::kMergingMadAsio, nullptr, CLSCTX_INPROC_SERVER,
                                  asio::kMergingMadAsio,
                                  reinterpret_cast<void**>(&driver));
    if (FAILED(hr) || !driver) {
        const HRESULT failure = FAILED(hr) ? hr : E_FAIL;
        NotifyLifecycle(WasapiSinkLifecycleEvent::AsioDriverLoad, failure);
        return failure;
    }
    driver_ = driver;

    if (driver_->init(GetDesktopWindow()) != asio::ASIOTrue) {
        NotifyLifecycle(WasapiSinkLifecycleEvent::AsioDriverLoad, E_FAIL);
        return E_FAIL;
    }

    char driverName[64]{};
    driver_->getDriverName(driverName);
    driverName[63] = '\0';
    const long driverVersion = driver_->getDriverVersion();
    NotifyDetail(L"asio driver loaded name=" +
                 std::wstring(driverName, driverName + std::strlen(driverName)) +
                 L" version=" + std::to_wstring(driverVersion));

    long inputs = 0;
    long outputs = 0;
    const auto channels = driver_->getChannels(&inputs, &outputs);
    if (channels != asio::ASE_OK) {
        NotifyLifecycle(WasapiSinkLifecycleEvent::AsioDriverLoad, HResultFromAsio(channels));
        return HResultFromAsio(channels);
    }
    if (outputs < static_cast<long>(kSupportedChannels)) {
        NotifyDetail(L"asio driver has too few outputs count=" + std::to_wstring(outputs));
        NotifyLifecycle(WasapiSinkLifecycleEvent::AsioDriverLoad, E_FAIL);
        return E_FAIL;
    }

    NotifyLifecycle(WasapiSinkLifecycleEvent::AsioDriverLoad, S_OK);
    return S_OK;
}

HRESULT AsioExclusiveSink::TrySetDriverRate(std::uint32_t requested) noexcept {
    if (!driver_) return E_UNEXPECTED;
    const auto canSampleRate = driver_->canSampleRate(
        static_cast<asio::ASIOSampleRate>(requested));
    if (canSampleRate != asio::ASE_OK) {
        return ammod::audio::kBitPerfectFormatUnavailable;
    }

    asio::ASIOSampleRate current = 0.0;
    const bool read = driver_->getSampleRate(&current) == asio::ASE_OK;
    if (!read || static_cast<std::uint32_t>(current + 0.5) != requested) {
        const auto set = driver_->setSampleRate(static_cast<asio::ASIOSampleRate>(requested));
        if (set != asio::ASE_OK) {
            NotifyDetail(L"asio setSampleRate failed rate=" + std::to_wstring(requested) +
                         L" asioError=" + std::to_wstring(set));
            return HResultFromAsio(set);
        }
        bool applied = false;
        for (int attempt = 0; attempt != 20; ++attempt) {
            if (ammod::ProcessExiting()) return E_ABORT;
            current = 0.0;
            if (driver_->getSampleRate(&current) == asio::ASE_OK &&
                static_cast<std::uint32_t>(current + 0.5) == requested) {
                applied = true;
                break;
            }
            Sleep(25);
        }
        if (!applied) {
            NotifyDetail(L"asio sample rate did not settle rate=" + std::to_wstring(requested));
            return E_FAIL;
        }
    }

    const auto applied = static_cast<std::uint32_t>(current + 0.5);
    appliedSampleRate_.store(applied, std::memory_order_release);
    config_.format.sampleRate = applied;
    return S_OK;
}

HRESULT AsioExclusiveSink::ApplySampleRate() noexcept {
    if (!driver_) return E_UNEXPECTED;
    const auto requested = config_.format.sampleRate;

    HRESULT hr = TrySetDriverRate(requested);
    if (FAILED(hr) && config_.allowResampling) {
        constexpr std::array<std::uint32_t, 2> kFallbacks{48000u, 44100u};
        for (const std::uint32_t fallback : kFallbacks) {
            if (fallback == requested) continue;
            hr = TrySetDriverRate(fallback);
            if (SUCCEEDED(hr)) {
                NotifyDetail(L"asio sample rate resampled fallback requested=" +
                             std::to_wstring(requested) + L" applied=" +
                             std::to_wstring(fallback));
                break;
            }
        }
    }

    if (FAILED(hr)) {
        NotifyDetail(L"asio sample rate rejected rate=" + std::to_wstring(requested));
        NotifyLifecycle(WasapiSinkLifecycleEvent::AsioSampleRate, hr);
        return hr;
    }

    NotifyDetail(L"asio sample rate applied rate=" +
                 std::to_wstring(appliedSampleRate_.load(std::memory_order_acquire)));
    NotifyLifecycle(WasapiSinkLifecycleEvent::AsioSampleRate, S_OK);
    return S_OK;
}

HRESULT AsioExclusiveSink::CreateDriverBuffers() noexcept {
    if (!driver_) return E_UNEXPECTED;

    long minSize = 0;
    long maxSize = 0;
    long preferred = 0;
    long granularity = 0;
    const auto sizeInfo = driver_->getBufferSize(&minSize, &maxSize, &preferred, &granularity);
    if (sizeInfo != asio::ASE_OK) {
        NotifyLifecycle(WasapiSinkLifecycleEvent::AsioBufferSize, HResultFromAsio(sizeInfo));
        return HResultFromAsio(sizeInfo);
    }

    const std::uint32_t requested = config_.periodFrames != 0
        ? config_.periodFrames
        : static_cast<std::uint32_t>(preferred > 0 ? preferred : minSize);
    const std::uint32_t chosen = ChooseBufferSize(requested, minSize, maxSize, granularity);
    if (chosen == 0) {
        NotifyLifecycle(WasapiSinkLifecycleEvent::AsioBufferSize, E_FAIL);
        return E_FAIL;
    }
    NotifyDetail(L"asio buffer size chosen=" + std::to_wstring(chosen) +
                 L" requested=" + std::to_wstring(requested) +
                 L" range=" + std::to_wstring(minSize) + L".." + std::to_wstring(maxSize) +
                 L" granularity=" + std::to_wstring(granularity));
    NotifyLifecycle(WasapiSinkLifecycleEvent::AsioBufferSize, S_OK);

    asio::ASIOChannelInfo channelInfo{};
    channelInfo.channel = 0;
    channelInfo.isInput = asio::ASIOFalse;
    const auto info = driver_->getChannelInfo(&channelInfo);
    if (info != asio::ASE_OK) {
        NotifyLifecycle(WasapiSinkLifecycleEvent::AsioBuffersCreated, HResultFromAsio(info));
        return HResultFromAsio(info);
    }
    driverSampleType_ = channelInfo.type;
    if (!ResolveSampleMode(EffectiveSourceValidBits(config_.format))) {
        NotifyDetail(L"asio sample type unsupported type=" + std::to_wstring(channelInfo.type) +
                     L" sourceBits=" +
                     std::to_wstring(EffectiveSourceValidBits(config_.format)));
        NotifyLifecycle(WasapiSinkLifecycleEvent::AsioBuffersCreated,
                        ammod::audio::kBitPerfectFormatUnavailable);
        return ammod::audio::kBitPerfectFormatUnavailable;
    }

    for (long channel = 0; channel < static_cast<long>(kSupportedChannels); ++channel) {
        bufferInfos_[channel].isInput = asio::ASIOFalse;
        bufferInfos_[channel].channelNum = channel;
        bufferInfos_[channel].buffers[0] = nullptr;
        bufferInfos_[channel].buffers[1] = nullptr;
    }

    callbacks_.bufferSwitch = &AsioExclusiveSink::BufferSwitchThunk;
    callbacks_.sampleRateDidChange = &AsioExclusiveSink::SampleRateChangedThunk;
    callbacks_.asioMessage = &AsioExclusiveSink::AsioMessageThunk;
    callbacks_.bufferSwitchTimeInfo = &AsioExclusiveSink::BufferSwitchTimeInfoThunk;

    const auto created = driver_->createBuffers(bufferInfos_,
                                                static_cast<long>(kSupportedChannels),
                                                static_cast<long>(chosen), &callbacks_);
    if (created != asio::ASE_OK) {
        NotifyLifecycle(WasapiSinkLifecycleEvent::AsioBuffersCreated, HResultFromAsio(created));
        return HResultFromAsio(created);
    }
    buffersCreated_ = true;

    try {
        interleaved_.assign(static_cast<std::size_t>(chosen) * kSupportedChannels, 0);
    } catch (const std::bad_alloc&) {
        NotifyLifecycle(WasapiSinkLifecycleEvent::AsioBuffersCreated, E_OUTOFMEMORY);
        return E_OUTOFMEMORY;
    }

    bufferFrames_ = chosen;
    WriteSilence(0);
    WriteSilence(1);

    NotifyDetail(L"asio buffers created size=" + std::to_wstring(chosen) +
                 L" channels=" + std::to_wstring(kSupportedChannels) +
                 L" sampleType=" + std::to_wstring(driverSampleType_) +
                 L" sampleBytes=" + std::to_wstring(sampleBytes_));
    NotifyLifecycle(WasapiSinkLifecycleEvent::AsioBuffersCreated, S_OK);
    return S_OK;
}

bool AsioExclusiveSink::ResolveSampleMode(std::uint16_t sourceBits) noexcept {
    switch (driverSampleType_) {
    case asio::ASIOSTInt32LSB:
        sampleMode_ = SampleMode::Int32Aligned;
        sampleBytes_ = 4;
        return true;
    case asio::ASIOSTInt32LSB24:
        if (sourceBits > 24) return false;
        sampleMode_ = SampleMode::Int32Aligned;
        sampleBytes_ = 4;
        return true;
    case asio::ASIOSTInt32LSB20:
        if (sourceBits > 20) return false;
        sampleMode_ = SampleMode::Int32Aligned;
        sampleBytes_ = 4;
        return true;
    case asio::ASIOSTInt32LSB18:
        if (sourceBits > 18) return false;
        sampleMode_ = SampleMode::Int32Aligned;
        sampleBytes_ = 4;
        return true;
    case asio::ASIOSTInt32LSB16:
        if (sourceBits > 16) return false;
        sampleMode_ = SampleMode::Int32Aligned;
        sampleBytes_ = 4;
        return true;
    case asio::ASIOSTInt24LSB:
        if (sourceBits > 24) return false;
        sampleMode_ = SampleMode::Int24Packed;
        sampleBytes_ = 3;
        return true;
    case asio::ASIOSTInt16LSB:
        if (sourceBits > 16) return false;
        sampleMode_ = SampleMode::Int16Packed;
        sampleBytes_ = 2;
        return true;
    default:
        return false;
    }
}

HRESULT AsioExclusiveSink::Start(IIntegerPcmSource& source) noexcept {
    if (ammod::ProcessExiting()) return E_ABORT;
    NotifyLifecycle(WasapiSinkLifecycleEvent::StartEnter, S_OK);
    const auto finish = [this](HRESULT result) noexcept {
        NotifyLifecycle(WasapiSinkLifecycleEvent::StartExit, result);
        return result;
    };
    if (state_.load(std::memory_order_acquire) != WasapiSinkState::Open ||
        !driver_ || bufferFrames_ == 0) {
        return finish(E_UNEXPECTED);
    }

    source_ = &source;
    waitingForSource_.store(false, std::memory_order_release);
    endOfStreamSubmitted_.store(false, std::memory_order_release);
    endOfStreamComplete_.store(false, std::memory_order_release);
    eosDrainCallbacksRemaining_.store(0, std::memory_order_release);
    resumeBlocked_.store(false, std::memory_order_release);
    WriteSilence(0);
    WriteSilence(1);

    g_activeSink.store(this, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    const auto started = driver_->start();
    if (started != asio::ASE_OK) {
        running_.store(false, std::memory_order_release);
        g_activeSink.store(nullptr, std::memory_order_release);
        source_ = nullptr;
        RecordError(HResultFromAsio(started));
        state_.store(WasapiSinkState::Faulted, std::memory_order_release);
        return finish(HResultFromAsio(started));
    }

    clientStarts_.fetch_add(1, std::memory_order_relaxed);
    state_.store(WasapiSinkState::Running, std::memory_order_release);
    NotifyLifecycle(WasapiSinkLifecycleEvent::AsioStarted, S_OK);
    return finish(S_OK);
}

void AsioExclusiveSink::Pause() noexcept {
    Stop();
}

void AsioExclusiveSink::Stop() noexcept {
    const auto current = state_.load(std::memory_order_acquire);
    if (current != WasapiSinkState::Running && !running_.load(std::memory_order_acquire)) return;

    running_.store(false, std::memory_order_release);
    if (ammod::ProcessExiting()) {
        g_activeSink.store(nullptr, std::memory_order_release);
        source_ = nullptr;
        state_.store(WasapiSinkState::Open, std::memory_order_release);
        return;
    }

    NotifyLifecycle(WasapiSinkLifecycleEvent::StopEnter, S_OK);

    HRESULT lifecycleResult = S_OK;
    if (driver_) {
        const auto stopped = driver_->stop();
        NotifyLifecycle(WasapiSinkLifecycleEvent::AsioStopped, HResultFromAsio(stopped));
        if (stopped != asio::ASE_OK && stopped != asio::ASE_NotPresent) {
            RecordError(HResultFromAsio(stopped));
            lifecycleResult = HResultFromAsio(stopped);
        }
    }
    g_activeSink.store(nullptr, std::memory_order_release);

    source_ = nullptr;
    waitingForSource_.store(false, std::memory_order_release);
    resumeBlocked_.store(false, std::memory_order_release);
    if (current != WasapiSinkState::Faulted) {
        state_.store(WasapiSinkState::Open, std::memory_order_release);
    }
    NotifyLifecycle(WasapiSinkLifecycleEvent::StopExit, lifecycleResult);
}

void AsioExclusiveSink::Close() noexcept {
    if (state_.load(std::memory_order_acquire) == WasapiSinkState::Closed &&
        !driver_ && !comInitialized_) {
        return;
    }

    if (ammod::ProcessExiting()) {
        running_.store(false, std::memory_order_release);
        g_activeSink.store(nullptr, std::memory_order_release);
        source_ = nullptr;
        driver_ = nullptr;
        buffersCreated_ = false;
        comInitialized_ = false;
        state_.store(WasapiSinkState::Closed, std::memory_order_release);
        return;
    }

    NotifyLifecycle(WasapiSinkLifecycleEvent::CloseEnter, S_OK);
    Stop();
    ReleaseDriver();
    std::fill(interleaved_.begin(), interleaved_.end(), 0);
    interleaved_.clear();
    bufferFrames_ = 0;
    appliedSampleRate_.store(0, std::memory_order_release);
    source_ = nullptr;
    state_.store(WasapiSinkState::Closed, std::memory_order_release);
    NotifyLifecycle(WasapiSinkLifecycleEvent::CloseExit,
                    static_cast<HRESULT>(lastError_.load(std::memory_order_acquire)));
}

void AsioExclusiveSink::ReleaseDriver() noexcept {
    if (ammod::ProcessExiting()) {
        driver_ = nullptr;
        buffersCreated_ = false;
        comInitialized_ = false;
        return;
    }
    if (driver_) {
        if (buffersCreated_) {
            const auto disposed = driver_->disposeBuffers();
            NotifyLifecycle(WasapiSinkLifecycleEvent::AsioBuffersDisposed,
                            HResultFromAsio(disposed));
            buffersCreated_ = false;
        }
        driver_->Release();
        driver_ = nullptr;
    }
    if (comInitialized_) {
        CoUninitialize();
        comInitialized_ = false;
    }
}

void AsioExclusiveSink::SetResumeBlocked(bool blocked) noexcept {
    resumeBlocked_.store(blocked, std::memory_order_release);
    if (!blocked && config_.sourceReadyEvent) SetEvent(config_.sourceReadyEvent);
}

void AsioExclusiveSink::BufferSwitchThunk(long bufferIndex,
                                          asio::ASIOBool /*directProcess*/) noexcept {
    if (auto* sink = g_activeSink.load(std::memory_order_acquire)) {
        sink->FillBuffer(bufferIndex);
    }
}

asio::ASIOTime* AsioExclusiveSink::BufferSwitchTimeInfoThunk(
    asio::ASIOTime* /*params*/, long bufferIndex, asio::ASIOBool /*directProcess*/) noexcept {
    if (auto* sink = g_activeSink.load(std::memory_order_acquire)) {
        sink->FillBuffer(bufferIndex);
    }
    return nullptr;
}

void AsioExclusiveSink::SampleRateChangedThunk(asio::ASIOSampleRate rate) noexcept {
    if (auto* sink = g_activeSink.load(std::memory_order_acquire)) {
        sink->appliedSampleRate_.store(static_cast<std::uint32_t>(rate + 0.5),
                                       std::memory_order_release);
    }
}

long AsioExclusiveSink::AsioMessageThunk(long selector, long value, void* /*message*/,
                                         double* /*opt*/) noexcept {
    switch (selector) {
    case asio::kAsioSelectorSupported:
        return (value == asio::kAsioEngineVersion || value == asio::kAsioSupportsTimeInfo ||
                value == asio::kAsioSupportsTimeCode ||
                value == asio::kAsioSelectorSupported) ? 1L : 0L;
    case asio::kAsioEngineVersion:
        return 2L;
    case asio::kAsioSupportsTimeInfo:
        return 1L;
    case asio::kAsioSupportsTimeCode:
        return 0L;
    default:
        return 0L;
    }
}

void AsioExclusiveSink::WriteSilence(long bufferIndex) noexcept {
    const auto index = static_cast<std::size_t>(bufferIndex & 1);
    const auto bytes = static_cast<std::size_t>(bufferFrames_) * sampleBytes_;
    if (bytes == 0) return;
    for (std::uint32_t channel = 0; channel < kSupportedChannels; ++channel) {
        if (void* destination = bufferInfos_[channel].buffers[index]) {
            std::memset(destination, 0, bytes);
        }
    }
}

void AsioExclusiveSink::FillBuffer(long bufferIndex) noexcept {
    if (!running_.load(std::memory_order_acquire) ||
        resumeBlocked_.load(std::memory_order_acquire) || !source_) {
        WriteSilence(bufferIndex);
        return;
    }

    if (endOfStreamSubmitted_.load(std::memory_order_acquire)) {
        WriteSilence(bufferIndex);
        auto remaining = eosDrainCallbacksRemaining_.load(std::memory_order_acquire);
        if (remaining > 0) {
            --remaining;
            eosDrainCallbacksRemaining_.store(remaining, std::memory_order_release);
        }
        if (remaining == 0) {
            endOfStreamComplete_.store(true, std::memory_order_release);
        }
        return;
    }

    if (silencePrimePending_.exchange(false, std::memory_order_acq_rel)) {
        WriteSilence(bufferIndex);
        controlledSilenceFrames_.fetch_add(bufferFrames_, std::memory_order_relaxed);
        return;
    }

    IIntegerPcmSource* source = source_;
    const HRESULT prep = source->Prepare(bufferFrames_);
    if (prep == kAudioSourceWouldBlock) {
        waitingForSource_.store(true, std::memory_order_release);
        sourceWaits_.fetch_add(1, std::memory_order_relaxed);
        WriteSilence(bufferIndex);
        return;
    }
    if (prep == S_FALSE) {
        waitingForSource_.store(false, std::memory_order_release);
        WriteSilence(bufferIndex);
        endOfStreamSubmitted_.store(true, std::memory_order_release);
        if (submittedFrames_.load(std::memory_order_acquire) == 0) {
            endOfStreamComplete_.store(true, std::memory_order_release);
        } else {
            eosDrainCallbacksRemaining_.store(2, std::memory_order_release);
        }
        return;
    }
    if (FAILED(prep)) {
        getBufferFailures_.fetch_add(1, std::memory_order_relaxed);
        underruns_.fetch_add(1, std::memory_order_relaxed);
        RecordError(prep);
        WriteSilence(bufferIndex);
        return;
    }

    std::uint32_t written = 0;
    bool endOfStream = false;
    const HRESULT hr = source->Fill(interleaved_.data(), bufferFrames_, written, endOfStream);
    if (hr == kAudioSourceWouldBlock) {
        waitingForSource_.store(true, std::memory_order_release);
        sourceWaits_.fetch_add(1, std::memory_order_relaxed);
        WriteSilence(bufferIndex);
        return;
    }
    waitingForSource_.store(false, std::memory_order_release);
    if (FAILED(hr) || written > bufferFrames_) {
        getBufferFailures_.fetch_add(1, std::memory_order_relaxed);
        underruns_.fetch_add(1, std::memory_order_relaxed);
        RecordError(FAILED(hr) ? hr : E_FAIL);
        WriteSilence(bufferIndex);
        return;
    }

    if (written < bufferFrames_) {
        std::memset(interleaved_.data() +
                        static_cast<std::size_t>(written) * kSupportedChannels,
                    0,
                    static_cast<std::size_t>(bufferFrames_ - written) *
                        kSupportedChannels * sizeof(std::int32_t));
        controlledSilenceFrames_.fetch_add(bufferFrames_ - written, std::memory_order_relaxed);
    }

    const auto index = static_cast<std::size_t>(bufferIndex & 1);
    for (std::uint32_t channel = 0; channel < kSupportedChannels; ++channel) {
        void* destination = bufferInfos_[channel].buffers[index];
        if (!destination) continue;
        switch (sampleMode_) {
        case SampleMode::Int32Aligned: {
            auto* output = static_cast<std::int32_t*>(destination);
            for (std::uint32_t frame = 0; frame < bufferFrames_; ++frame) {
                output[frame] = interleaved_[static_cast<std::size_t>(frame) *
                                                 kSupportedChannels + channel];
            }
            break;
        }
        case SampleMode::Int24Packed: {
            auto* output = static_cast<std::uint8_t*>(destination);
            for (std::uint32_t frame = 0; frame < bufferFrames_; ++frame) {
                const auto value = static_cast<std::uint32_t>(
                    interleaved_[static_cast<std::size_t>(frame) * kSupportedChannels +
                                 channel]) >> 8u;
                output[static_cast<std::size_t>(frame) * 3u] = static_cast<std::uint8_t>(value);
                output[static_cast<std::size_t>(frame) * 3u + 1u] =
                    static_cast<std::uint8_t>(value >> 8u);
                output[static_cast<std::size_t>(frame) * 3u + 2u] =
                    static_cast<std::uint8_t>(value >> 16u);
            }
            break;
        }
        case SampleMode::Int16Packed: {
            auto* output = static_cast<std::uint8_t*>(destination);
            for (std::uint32_t frame = 0; frame < bufferFrames_; ++frame) {
                const auto value = static_cast<std::uint32_t>(
                    interleaved_[static_cast<std::size_t>(frame) * kSupportedChannels +
                                 channel]) >> 16u;
                output[static_cast<std::size_t>(frame) * 2u] = static_cast<std::uint8_t>(value);
                output[static_cast<std::size_t>(frame) * 2u + 1u] =
                    static_cast<std::uint8_t>(value >> 8u);
            }
            break;
        }
        }
    }

    submittedFrames_.fetch_add(bufferFrames_, std::memory_order_relaxed);
    submittedBuffers_.fetch_add(1, std::memory_order_relaxed);
    if (endOfStream) {
        endOfStreamSubmitted_.store(true, std::memory_order_release);
        eosDrainCallbacksRemaining_.store(2, std::memory_order_release);
    }
}

void AsioExclusiveSink::RecordError(HRESULT error) noexcept {
    if (FAILED(error)) lastError_.store(error, std::memory_order_release);
}

void AsioExclusiveSink::NotifyLifecycle(WasapiSinkLifecycleEvent event,
                                        HRESULT result) noexcept {
    if (config_.onLifecycle) config_.onLifecycle(config_.lifecycleContext, event, result);
}

void AsioExclusiveSink::NotifyDetail(const std::wstring& text) noexcept {
    if (config_.onDetail) config_.onDetail(config_.detailContext, text.c_str());
}

WasapiSinkStats AsioExclusiveSink::Stats() const noexcept {
    WasapiSinkStats stats{};
    stats.submittedFrames = submittedFrames_.load(std::memory_order_acquire);
    stats.submittedBuffers = submittedBuffers_.load(std::memory_order_acquire);
    stats.controlledSilenceFrames = controlledSilenceFrames_.load(std::memory_order_acquire);
    stats.sourceWaits = sourceWaits_.load(std::memory_order_acquire);
    stats.underruns = underruns_.load(std::memory_order_acquire);
    stats.getBufferFailures = getBufferFailures_.load(std::memory_order_acquire);
    stats.releaseBufferFailures = releaseBufferFailures_.load(std::memory_order_acquire);
    stats.lastError = static_cast<HRESULT>(lastError_.load(std::memory_order_acquire));
    stats.clockReadResult = S_OK;
    stats.clientStarts = clientStarts_.load(std::memory_order_acquire);
    stats.startsBeforeFirstBuffer = 0;
    stats.endOfStreamSubmitted = endOfStreamSubmitted_.load(std::memory_order_acquire);
    stats.endOfStreamComplete = endOfStreamComplete_.load(std::memory_order_acquire);
    return stats;
}

} // namespace ammod::audio_v2
