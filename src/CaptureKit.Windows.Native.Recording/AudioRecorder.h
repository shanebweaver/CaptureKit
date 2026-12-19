#pragma once
#include <windows.h>
#include <cstdint>
#include "CallbackTypes.h"
#include "ScreenRecorder.h"

struct AudioRecordingOptions
{
    const wchar_t* outputPath;
    uint32_t captureAudio;
    const wchar_t* audioInputSourceId;
    uint32_t audioInputVolumePercentage;
};

// Keep the V1 layout intact for callers compiled against earlier SDKs.
struct AudioRecordingOptionsV2
{
    uint32_t size;    // sizeof(AudioRecordingOptionsV2)
    uint32_t format;  // 0 = WAV, 1 = MP3
    AudioRecordingOptions common;
};

extern "C"
{
    __declspec(dllexport) CaptureRecorderResult StartAudioRecording(const AudioRecordingOptions* options);
    __declspec(dllexport) CaptureRecorderResult StartAudioRecordingV2(const AudioRecordingOptionsV2* options);
    __declspec(dllexport) CaptureRecorderResult CancelAudioRecording();
    __declspec(dllexport) CaptureRecorderResult PauseAudioRecording();
    __declspec(dllexport) CaptureRecorderResult ResumeAudioRecording();
    __declspec(dllexport) CaptureRecorderResult StopAudioRecording();
    __declspec(dllexport) CaptureRecorderResult SetAudioRecordingEnabled(uint32_t enabled);
    __declspec(dllexport) CaptureRecorderResult SetAudioRecordingInputSource(const wchar_t* sourceId);
    __declspec(dllexport) CaptureRecorderResult SetAudioRecordingInputVolume(uint32_t volumePercentage);
    __declspec(dllexport) CaptureRecorderResult RegisterAudioRecordingSampleCallback(AudioSampleCallback callback);
    __declspec(dllexport) CaptureRecorderResult RegisterRecordedAudioSampleCallback(RecordedAudioSampleCallback callback);
}
