#include "usbipdcpp/device/audio_sinks/AudioSink.h"
#include "usbipdcpp/device/audio_sources/AudioSource.h"

namespace usbipdcpp::device {

AudioSource::~AudioSource() = default;

AudioSink::~AudioSink() = default;

void AudioSink::reset() {
}

} // namespace usbipdcpp::device
