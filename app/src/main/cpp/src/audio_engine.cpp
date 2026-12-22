#include "loko2k_subsystems.h"

#ifdef LOKO2K_HAS_AAUDIO
#include <aaudio/AAudio.h>
#endif

namespace loko2k {

EngineStatus AudioEngine::initialize(int32_t sampleRateHz, std::string& outReport) {
#ifdef LOKO2K_HAS_AAUDIO
    AAudioStreamBuilder* builder = nullptr;
    aaudio_result_t rc = AAudio_createStreamBuilder(&builder);
    if (rc != AAUDIO_OK || !builder) {
        outReport = "AAudio_createStreamBuilder failed: " + std::to_string(rc);
        return EngineStatus::AudioInitFailed;
    }
    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setPerformanceMode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setChannelCount(builder, 2);
    if (sampleRateHz > 0) {
        AAudioStreamBuilder_setSampleRate(builder, sampleRateHz);
    }

    AAudioStream* stream = nullptr;
    rc = AAudioStreamBuilder_openStream(builder, &stream);
    AAudioStreamBuilder_delete(builder);
    if (rc != AAUDIO_OK || !stream) {
        outReport = "AAudioStreamBuilder_openStream failed: " + std::to_string(rc);
        return EngineStatus::AudioInitFailed;
    }

    streamHandle_ = stream;
    initialized_ = true;
    outReport = "AAudio stereo PCM float stream opened.";
    return EngineStatus::Ok;
#else
    (void)sampleRateHz;
    outReport = "Built without AAudio headers (LOKO2K_HAS_AAUDIO undefined).";
    return EngineStatus::AudioInitFailed;
#endif
}

void AudioEngine::shutdown() {
#ifdef LOKO2K_HAS_AAUDIO
    if (streamHandle_) {
        auto* stream = static_cast<AAudioStream*>(streamHandle_);
        AAudioStream_close(stream);
        streamHandle_ = nullptr;
    }
#endif
    initialized_ = false;
}

} // namespace loko2k
