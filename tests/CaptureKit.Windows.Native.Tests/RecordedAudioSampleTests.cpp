#include "pch.h"
#include "CppUnitTest.h"
#include "WindowsAudioCaptureSession.h"
#include "WindowsAudioSinkWriterFactory.h"
#include "TemporaryMp3.h"
#include "SimpleMediaClock.h"
#include <ks.h>
#include <ksmedia.h>
#include <cstddef>
#include <fstream>
#include <future>
#include <new>
#include <chrono>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace CaptureInteropTests
{
    // Protect the cross-language ABI on both supported 64-bit architectures.
    static_assert(sizeof(RecordedAudioSampleData) == 40);
    static_assert(offsetof(RecordedAudioSampleData, firstFrame) == 8);
    static_assert(offsetof(RecordedAudioSampleData, encoding) == 32);
    static_assert(sizeof(AudioSampleData) == 32);

    namespace
    {
        WAVEFORMATEXTENSIBLE Format(WORD tag = WAVE_FORMAT_PCM, WORD bits = 16)
        {
            WAVEFORMATEXTENSIBLE result{};
            result.Format = { tag, 2, 48000, 48000u * 2u * bits / 8u,
                static_cast<WORD>(2 * bits / 8), bits, 0 };
            return result;
        }

        class Source final : public IAudioCaptureSource
        {
        public:
            WAVEFORMATEXTENSIBLE format = Format();
            AudioSampleReadyCallback callback;
            bool enabled = true;
            bool running = false;
            bool Initialize(HRESULT* hr) override { if (hr) *hr = S_OK; return true; }
            bool Start(HRESULT* hr) override { running = true; if (hr) *hr = S_OK; return true; }
            void Stop() override { running = false; }
            WAVEFORMATEX* GetFormat() const override { return const_cast<WAVEFORMATEX*>(&format.Format); }
            void SetAudioSampleReadyCallback(AudioSampleReadyCallback value) override { callback = std::move(value); }
            void SetEnabled(bool value) override { enabled = value; }
            bool IsEnabled() const override { return enabled; }
            void SetVolume(uint32_t) override {}
            bool IsRunning() const override { return running; }
            bool SetInputDeviceId(const wchar_t*, HRESULT* hr) override { if (hr) *hr = S_OK; return true; }
            void SetClockWriter(IMediaClockWriter*) override {}
            void Emit(std::span<const uint8_t> bytes, LONGLONG timestamp = 0)
            {
                if (callback) callback({ bytes, timestamp, &format.Format });
            }
        };

        class Sink final : public IAudioSinkWriter
        {
        public:
            HRESULT result = S_OK;
            int writes = 0;
            int finalizeCalls = 0;
            HRESULT finalizeResult = S_OK;
            bool throwOnWrite = false;
            bool throwOnFinalize = false;
            std::vector<uint8_t> accepted;
            std::unique_ptr<IAudioSinkWriter> output;
            bool Initialize(const wchar_t* path, WAVEFORMATEX* format, long* hr) override
            {
                if (output) return output->Initialize(path, format, hr);
                if (hr) *hr = S_OK;
                return true;
            }
            long WriteAudioSample(std::span<const uint8_t> data, int64_t timestamp) override
            {
                ++writes;
                if (throwOnWrite) throw std::bad_alloc();
                if (output) result = output->WriteAudioSample(data, timestamp);
                if (result == S_OK) accepted.insert(accepted.end(), data.begin(), data.end());
                return result;
            }
            long Finalize() override
            {
                ++finalizeCalls;
                if (throwOnFinalize) throw std::bad_alloc();
                return output ? output->Finalize() : finalizeResult;
            }
            long Discard() override
            {
                return output ? output->Discard() : Finalize();
            }
        };

        struct Fixture
        {
            inline static thread_local Fixture* current = nullptr;
            Source* source;
            Sink* sink;
            std::unique_ptr<WindowsAudioCaptureSession> session;
            std::vector<RecordedAudioSampleData> received;
            std::vector<uint8_t> observedBytes;
            int legacyCalls = 0;

            explicit Fixture(WAVEFORMATEXTENSIBLE format = Format(), const wchar_t* path = nullptr,
                AudioRecordingFormat recordingFormat = AudioRecordingFormat::Wav)
            {
                current = this;
                auto audio = std::make_unique<Source>();
                source = audio.get();
                source->format = format;
                auto writer = std::make_unique<Sink>();
                sink = writer.get();
                AudioRecordingConfig config(path ? path : L"unused.wav", true, L"", 100);
                config.format = recordingFormat;
                if (path) sink->output = WindowsAudioSinkWriterFactory().CreateSinkWriter(config.format);
                session = std::make_unique<WindowsAudioCaptureSession>(
                    config,
                    std::make_unique<SimpleMediaClock>(), std::move(audio), std::move(writer));
                Assert::IsTrue(session->Initialize());
                Assert::IsTrue(SUCCEEDED(session->SetRecordedAudioSampleCallback(Record)));
                session->SetAudioSampleCallback([](const AudioSampleData*) { ++current->legacyCalls; });
            }
            ~Fixture() { if (session) session->Stop(); current = nullptr; }
            static void __stdcall Record(const RecordedAudioSampleData* data)
            {
                // The callback must see bytes that have already been accepted.
                Assert::IsTrue(current->sink->accepted.size() >=
                    static_cast<size_t>(data->firstFrame + data->numFrames) * data->blockAlign);
                current->received.push_back(*data);
                current->observedBytes.insert(current->observedBytes.end(), data->pData,
                    data->pData + static_cast<size_t>(data->numFrames) * data->blockAlign);
            }
            void EmitFrames(UINT32 frames, LONGLONG timestamp = 0)
            {
                std::vector<uint8_t> bytes(static_cast<size_t>(frames) * source->format.Format.nBlockAlign, 0);
                source->Emit(bytes, timestamp);
            }
        };

        struct TemporaryWave
        {
            wchar_t path[MAX_PATH]{};
            TemporaryWave()
            {
                wchar_t directory[MAX_PATH]{};
                Assert::IsTrue(GetTempPathW(MAX_PATH, directory) != 0);
                Assert::IsTrue(GetTempFileNameW(directory, L"cka", 0, path) != 0);
            }
            ~TemporaryWave() { DeleteFileW(path); }
        };

        struct CallbackGate
        {
            inline static CallbackGate* active = nullptr;
            std::promise<void> entered;
            std::shared_future<void> release;
            static void __stdcall Callback(const RecordedAudioSampleData*)
            {
                active->entered.set_value();
                active->release.wait();
            }
        };
    }

    TEST_CLASS(RecordedAudioSampleTests)
    {
    public:
        TEST_METHOD(FramePositionsFollowWritesAndExcludePauseTime)
        {
            Fixture fixture;
            fixture.EmitFrames(100); // Monitoring before Start is excluded.
            fixture.session->Start();
            fixture.EmitFrames(480, 9000000);
            fixture.session->Pause();
            fixture.EmitFrames(2400, 10000000);
            fixture.session->Resume();
            fixture.EmitFrames(240, 80000000); // Wall clock jump is irrelevant.
            fixture.session->Stop();
            fixture.EmitFrames(100);
            Assert::AreEqual(size_t(2), fixture.received.size());
            Assert::AreEqual(0LL, fixture.received[0].firstFrame);
            Assert::AreEqual(480LL, fixture.received[1].firstFrame);
            Assert::AreEqual(UINT32(240), fixture.received[1].numFrames);
            Assert::AreEqual(2, fixture.sink->writes);
            Assert::AreEqual(1, fixture.sink->finalizeCalls);
        }

        TEST_METHOD(LateRegistrationStillUsesRecordingOrigin)
        {
            Fixture fixture;
            fixture.session->SetRecordedAudioSampleCallback(nullptr);
            fixture.session->Start();
            fixture.EmitFrames(480);
            fixture.session->SetRecordedAudioSampleCallback(Fixture::Record);
            fixture.EmitFrames(240);
            Assert::AreEqual(480LL, fixture.received.at(0).firstFrame);
        }

        TEST_METHOD(NewSessionRestartsAtFrameZero)
        {
            { Fixture first; first.session->Start(); first.EmitFrames(480); }
            Fixture second;
            second.session->Start();
            second.EmitFrames(240);
            Assert::AreEqual(0LL, second.received.at(0).firstFrame);
        }

        TEST_METHOD(FailedOrIncompleteWritesDoNotPublishOrResume)
        {
            for (HRESULT result : { E_FAIL, S_FALSE })
            {
                Fixture fixture;
                fixture.session->Start();
                fixture.EmitFrames(480);
                fixture.sink->result = result;
                fixture.EmitFrames(240);
                fixture.sink->result = S_OK;
                fixture.EmitFrames(240);
                Assert::AreEqual(size_t(1), fixture.received.size());
                Assert::AreEqual(1, fixture.legacyCalls);
                Assert::AreEqual(2, fixture.sink->writes);
                Assert::IsFalse(fixture.source->enabled);
                HRESULT hr = S_OK;
                Assert::IsFalse(fixture.session->Stop(&hr));
                Assert::IsTrue(FAILED(hr));
                Assert::AreEqual(1, fixture.sink->finalizeCalls);
            }
        }

        TEST_METHOD(StopReportsFinalizationFailureAndDoesNotFinalizeTwice)
        {
            for (HRESULT result : { HRESULT_FROM_WIN32(ERROR_DISK_FULL), S_FALSE })
            {
                Fixture fixture;
                Assert::IsTrue(fixture.session->Start());
                fixture.EmitFrames(480);
                fixture.sink->finalizeResult = result;
                const HRESULT expected = FAILED(result) ? result : E_FAIL;

                for (int attempt = 0; attempt < 2; ++attempt)
                {
                    HRESULT hr = S_OK;
                    Assert::IsFalse(fixture.session->Stop(&hr));
                    Assert::AreEqual(expected, hr);
                }
                Assert::IsFalse(fixture.source->IsRunning());
                Assert::AreEqual(1, fixture.sink->finalizeCalls);
            }
        }

        TEST_METHOD(WriterExceptionsBecomeStopFailuresAndStillReleaseTheSession)
        {
            for (bool duringWrite : { true, false })
            {
                Fixture fixture;
                Assert::IsTrue(fixture.session->Start());
                fixture.sink->throwOnWrite = duringWrite;
                fixture.sink->throwOnFinalize = !duringWrite;
                fixture.EmitFrames(240);

                HRESULT hr = S_OK;
                Assert::IsFalse(fixture.session->Stop(&hr));
                Assert::AreEqual(E_OUTOFMEMORY, hr);
                Assert::AreEqual(1, fixture.sink->finalizeCalls);
                Assert::AreEqual(duringWrite ? size_t(0) : size_t(1), fixture.received.size());
                Assert::IsFalse(fixture.source->IsRunning());
            }
        }

        TEST_METHOD(WriteFailureTakesPrecedenceOverFinalizationFailure)
        {
            Fixture fixture;
            Assert::IsTrue(fixture.session->Start());
            fixture.sink->result = E_ACCESSDENIED;
            fixture.EmitFrames(240);
            fixture.sink->finalizeResult = E_FAIL;

            HRESULT hr = S_OK;
            Assert::IsFalse(fixture.session->Stop(&hr));
            Assert::AreEqual(E_ACCESSDENIED, hr);
            Assert::AreEqual(1, fixture.sink->finalizeCalls);
            Assert::IsTrue(fixture.received.empty());
        }

        TEST_METHOD(EmptyAndPartialFramesAreNotWrittenOrCounted)
        {
            Fixture fixture;
            fixture.session->Start();
            fixture.source->Emit({});
            const uint8_t incomplete[] = { 1, 2, 3 };
            fixture.source->Emit(incomplete);
            fixture.EmitFrames(1);
            Assert::AreEqual(1, fixture.sink->writes);
            Assert::AreEqual(0LL, fixture.received.at(0).firstFrame);
        }

        TEST_METHOD(FormatChangeCannotCorruptExistingWavTimeline)
        {
            Fixture fixture;
            fixture.session->Start();
            fixture.EmitFrames(480);
            fixture.source->format.Format.nSamplesPerSec = 44100;
            fixture.EmitFrames(441);
            Assert::AreEqual(1, fixture.sink->writes);
            Assert::AreEqual(size_t(1), fixture.received.size());
            HRESULT hr = S_OK;
            Assert::IsFalse(fixture.session->Stop(&hr));
            Assert::AreEqual(E_INVALIDARG, hr);
        }

        TEST_METHOD(EncodingComesFromFormatEvenForIdenticalSilentBytes)
        {
            for (WORD tag : { WAVE_FORMAT_PCM, WAVE_FORMAT_IEEE_FLOAT })
            {
                Fixture fixture(Format(tag, 32));
                fixture.session->Start();
                fixture.EmitFrames(480);
                const auto& data = fixture.received.at(0);
                Assert::AreEqual(UINT32(48000), data.sampleRate);
                Assert::AreEqual(UINT16(2), data.channels);
                Assert::AreEqual(UINT16(32), data.bitsPerSample);
                Assert::AreEqual(UINT16(32), data.validBitsPerSample);
                Assert::AreEqual(UINT16(8), data.blockAlign);
                Assert::IsTrue(data.encoding == (tag == WAVE_FORMAT_PCM
                    ? AudioSampleEncoding::PcmInteger : AudioSampleEncoding::IeeeFloat));
                Assert::IsTrue(fixture.observedBytes == fixture.sink->accepted);
            }
        }

        TEST_METHOD(ExtensibleFormatPreservesEncodingAndValidBits)
        {
            auto format = Format(WAVE_FORMAT_EXTENSIBLE, 32);
            format.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
            format.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
            format.Samples.wValidBitsPerSample = 24;
            { Fixture fixture(format); fixture.session->Start(); fixture.EmitFrames(1);
              Assert::IsTrue(fixture.received.at(0).encoding == AudioSampleEncoding::PcmInteger);
              Assert::AreEqual(UINT16(24), fixture.received.at(0).validBitsPerSample); }
            format.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
            format.Samples.wValidBitsPerSample = 32;
            Fixture fixture(format);
            fixture.session->Start();
            fixture.EmitFrames(1);
            Assert::IsTrue(fixture.received.at(0).encoding == AudioSampleEncoding::IeeeFloat);
        }

        TEST_METHOD(UnrecognizedFormatIsNeverGuessed)
        {
            Fixture fixture(Format(WAVE_FORMAT_EXTENSIBLE, 32)); // Missing extensible fields.
            fixture.session->Start();
            fixture.EmitFrames(1);
            Assert::IsTrue(fixture.received.at(0).encoding == AudioSampleEncoding::Unknown);
        }

        TEST_METHOD(CallbackRemovalStopsDeliveryWithoutStoppingWrites)
        {
            Fixture fixture;
            fixture.session->Start();
            fixture.EmitFrames(480);
            fixture.session->SetRecordedAudioSampleCallback(nullptr);
            fixture.EmitFrames(480);
            Assert::AreEqual(size_t(1), fixture.received.size());
            Assert::AreEqual(2, fixture.sink->writes);
        }

        TEST_METHOD(FinalizedWavContainsExactlyTheReportedFramesAndBytes)
        {
            for (WORD tag : { WAVE_FORMAT_PCM, WAVE_FORMAT_IEEE_FLOAT })
            {
                TemporaryWave file;
                Fixture fixture(Format(tag, 32), file.path);
                fixture.session->Start();
                const uint8_t signal[] = { 0, 0, 0, 63, 0, 0, 0, 191 };
                fixture.source->Emit(signal, 90000000);
                fixture.EmitFrames(481);
                fixture.session->Pause();
                fixture.EmitFrames(123);
                fixture.session->Resume();
                fixture.EmitFrames(240);
                Assert::IsTrue(fixture.session->Stop());

                std::ifstream input(file.path, std::ios::binary);
                std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(input)), {});
                const size_t dataSizeOffset = tag == WAVE_FORMAT_PCM ? 40 : 42;
                UINT32 dataSize = 0, riffSize = 0;
                Assert::IsTrue(bytes.size() >= dataSizeOffset + 4);
                memcpy(&dataSize, bytes.data() + dataSizeOffset, 4);
                memcpy(&riffSize, bytes.data() + 4, 4);
                Assert::AreEqual(UINT32(722 * 8), dataSize);
                Assert::AreEqual(bytes.size() - 8, size_t(riffSize));
                Assert::AreEqual(482LL, fixture.received.at(2).firstFrame);
                const std::vector<uint8_t> saved(bytes.begin() + dataSizeOffset + 4, bytes.end());
                Assert::IsTrue(saved == fixture.observedBytes);
            }
        }

        TEST_METHOD(Mp3RecordingKeepsOriginalFloatBytesAndFramePositionsAcrossPause)
        {
            TemporaryMp3 file;
            Fixture fixture(Format(WAVE_FORMAT_IEEE_FLOAT, 32), file.path.c_str(), AudioRecordingFormat::Mp3);
            Assert::IsTrue(fixture.session->Start());
            const std::vector<float> samples(2 * 480, 0.25f);
            const auto bytes = reinterpret_cast<const uint8_t*>(samples.data());
            const std::vector<uint8_t> packet(bytes, bytes + samples.size() * sizeof(float));
            fixture.source->Emit(packet, 100);
            fixture.session->Pause();
            fixture.EmitFrames(48000, 200);
            fixture.session->Resume();
            fixture.source->Emit(packet, 99000000);
            fixture.session->Pause();
            Assert::IsFalse(std::filesystem::exists(file.path));
            Assert::IsTrue(std::async(std::launch::async, [&] { return fixture.session->Stop(); }).get());
            Assert::IsTrue(std::filesystem::file_size(file.path) > 0);
            Assert::AreEqual(size_t(2), fixture.received.size());
            Assert::AreEqual(2, fixture.legacyCalls);
            Assert::AreEqual(480LL, fixture.received.back().firstFrame);
            Assert::IsTrue(fixture.received.front().encoding == AudioSampleEncoding::IeeeFloat);
            auto expected = packet;
            expected.insert(expected.end(), packet.begin(), packet.end());
            Assert::IsTrue(expected == fixture.observedBytes);
        }

        TEST_METHOD(Mp3CancelAndSessionDisposalNeverPublish)
        {
            for (bool cancel : { true, false })
            {
                TemporaryMp3 file;
                Fixture fixture(Format(), file.path.c_str(), AudioRecordingFormat::Mp3);
                Assert::IsTrue(fixture.session->Start());
                fixture.EmitFrames(48000);
                if (cancel)
                {
                    fixture.session->Cancel();
                    HRESULT hr = S_OK;
                    Assert::IsFalse(fixture.session->Stop(&hr));
                    Assert::AreEqual(HRESULT_FROM_WIN32(ERROR_CANCELLED), hr);
                }
                else
                {
                    fixture.session.reset();
                }
                Assert::IsTrue(std::filesystem::is_empty(file.directory));
            }
        }

        TEST_METHOD(Mp3FormatDriftDiscardsAlreadyEncodedFrames)
        {
            TemporaryMp3 file;
            Fixture fixture(Format(), file.path.c_str(), AudioRecordingFormat::Mp3);
            Assert::IsTrue(fixture.session->Start());
            fixture.EmitFrames(48000);
            fixture.source->format.Format.nSamplesPerSec = 32000;
            fixture.EmitFrames(480);
            HRESULT hr = S_OK;
            Assert::IsFalse(fixture.session->Stop(&hr));
            Assert::AreEqual(E_INVALIDARG, hr);
            Assert::AreEqual(size_t(1), fixture.received.size());
            Assert::IsTrue(std::filesystem::is_empty(file.directory),
                L"Session-level errors must discard pending MP3 data.");
        }

        TEST_METHOD(StopAndUnregisterDrainAnInFlightCallback)
        {
            using namespace std::chrono_literals;
            for (bool stop : { false, true })
            {
                Fixture fixture;
                std::promise<void> release;
                CallbackGate gate;
                gate.release = release.get_future().share();
                CallbackGate::active = &gate;
                fixture.session->SetAudioSampleCallback(nullptr);
                fixture.session->SetRecordedAudioSampleCallback(CallbackGate::Callback);
                fixture.session->Start();
                auto producer = std::async(std::launch::async, [&] { fixture.EmitFrames(1); });
                bool entered = gate.entered.get_future().wait_for(2s) == std::future_status::ready;
                std::promise<void> removing;
                auto removal = std::async(std::launch::async, [&] {
                    removing.set_value();
                    if (stop) fixture.session->Stop();
                    else fixture.session->SetRecordedAudioSampleCallback(nullptr);
                });
                removing.get_future().wait();
                bool drained = removal.wait_for(50ms) == std::future_status::timeout;
                release.set_value();
                producer.get();
                removal.get();
                CallbackGate::active = nullptr;
                Assert::IsTrue(entered);
                Assert::IsTrue(drained, L"Removal must not return while native code can still call the delegate.");
            }
        }
    };
}
