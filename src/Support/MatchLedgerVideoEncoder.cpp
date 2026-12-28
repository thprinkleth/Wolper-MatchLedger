#include "Support/MatchLedgerVideoEncoder.h"

#include <codecapi.h>
#include <mfapi.h>
#include <mferror.h>
#include <wrl/implements.h>

#include <cstring>
#include <cwchar>
#include <iterator>
#include <string_view>
#include <utility>
#include <vector>

namespace MatchLedger::VideoFile {
    using Microsoft::WRL::ComPtr;

    namespace {

        LONGLONG TimeOfFrame(int frame, int framesPerSecond) {
            constexpr LONGLONG TicksPerSecond = 10'000'000;
            return frame * TicksPerSecond / framesPerSecond;
        }

        HRESULT MakeType(const GUID& subtype, const Format& format, ComPtr<IMFMediaType>& type) {
            HRESULT result = MFCreateMediaType(&type);
            if (SUCCEEDED(result)) result = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            if (SUCCEEDED(result)) result = type->SetGUID(MF_MT_SUBTYPE, subtype);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
            if (SUCCEEDED(result)) result = MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, static_cast<UINT32>(format.width), static_cast<UINT32>(format.height));
            if (SUCCEEDED(result)) result = MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, static_cast<UINT32>(format.framesPerSecond), 1);
            if (SUCCEEDED(result)) result = MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
            if (SUCCEEDED(result)) result = type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
            return result;
        }

        // An encoder that doesn't take one still encodes.
        void Set(ICodecAPI* settings, const GUID& name, UINT32 value) {
            if (!settings) return;
            VARIANT held{};
            held.vt = VT_UI4;
            held.ulVal = value;
            settings->SetValue(&name, &held);
        }

        std::vector<ComPtr<IMFActivate>> Encoders(bool hardware) {
            const MFT_REGISTER_TYPE_INFO from{MFMediaType_Video, MFVideoFormat_NV12}, to{MFMediaType_Video, MFVideoFormat_H264};
            const UINT32 kind = hardware ? MFT_ENUM_FLAG_HARDWARE : MFT_ENUM_FLAG_SYNCMFT;
            IMFActivate** found = nullptr;
            UINT32 count = 0;
            if (FAILED(MFTEnumEx(MFT_CATEGORY_VIDEO_ENCODER, kind | MFT_ENUM_FLAG_SORTANDFILTER, &from, &to, &found, &count))) return {};
            std::vector<ComPtr<IMFActivate>> encoders(count);
            for (UINT32 i = 0; i < count; ++i)
                encoders[i].Attach(found[i]);
            CoTaskMemFree(found);
            return encoders;
        }

        bool MadeFor(IMFActivate* encoder, IDXGIAdapter* adapter) {
            constexpr std::wstring_view Prefix = L"VEN_";
            wchar_t vendor[32]{};
            DXGI_ADAPTER_DESC card{};
            if (FAILED(encoder->GetString(MFT_ENUM_HARDWARE_VENDOR_ID_Attribute, vendor, static_cast<UINT32>(std::size(vendor)), nullptr)) || FAILED(adapter->GetDesc(&card))) return false;
            return std::wstring_view(vendor).starts_with(Prefix) && std::wcstoul(vendor + Prefix.size(), nullptr, 16) == card.VendorId;
        }

        void SetTime(IMFSample* sample, int frame, int framesPerSecond) {
            const LONGLONG at = TimeOfFrame(frame, framesPerSecond);
            sample->SetSampleTime(at);
            sample->SetSampleDuration(TimeOfFrame(frame + 1, framesPerSecond) - at);
        }

        // Told by Media Foundation that nothing uses the sample of a picture any more.
        class LetGo : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IMFAsyncCallback> {
        public:
            explicit LetGo(std::shared_ptr<const void> picture) : picture_(std::move(picture)) {}

            STDMETHODIMP GetParameters(DWORD*, DWORD*) override {
                return E_NOTIMPL;
            }

            STDMETHODIMP Invoke(IMFAsyncResult*) override {
                picture_.reset();
                return S_OK;
            }

        private:
            std::shared_ptr<const void> picture_;
        };

    } // namespace

    ComPtr<IMFSample> SampleOf(const Rows& rows, int frame, int framesPerSecond) {
        const DWORD bytes = rows.bytes * rows.count;
        ComPtr<IMFMediaBuffer> buffer;
        BYTE* data = nullptr;
        if (FAILED(MFCreateMemoryBuffer(bytes, &buffer)) || FAILED(buffer->Lock(&data, nullptr, nullptr))) return nullptr;
        for (DWORD row = 0; row < rows.count; ++row)
            std::memcpy(data + static_cast<std::size_t>(row) * rows.bytes, rows.first + row * rows.pitch, rows.bytes);
        buffer->Unlock();
        buffer->SetCurrentLength(bytes);

        ComPtr<IMFSample> sample;
        if (FAILED(MFCreateSample(&sample)) || FAILED(sample->AddBuffer(buffer.Get()))) return nullptr;
        SetTime(sample.Get(), frame, framesPerSecond);
        return sample;
    }

    std::unique_ptr<Encoder> Encoder::Open(const Format& format, int framesPerKey, bool hardware, IDXGIAdapter* adapter) {
        for (const auto& source : Encoders(hardware)) {
            if (adapter && !MadeFor(source.Get(), adapter)) continue;
            std::unique_ptr<Encoder> encoder(new Encoder());
            encoder->source_ = source;
            encoder->format_ = format;
            if (SUCCEEDED(encoder->Start(format, framesPerKey, adapter))) return encoder;
        }
        return nullptr;
    }

    Encoder::~Encoder() {
        if (source_) source_->ShutdownObject();
    }

    HRESULT Encoder::UseDevice(IDXGIAdapter* adapter, IMFAttributes* attributes) {
        UINT32 takesTextures = FALSE;
        if (attributes) attributes->GetUINT32(MF_SA_D3D11_AWARE, &takesTextures);
        if (!takesTextures) return MF_E_UNSUPPORTED_D3D_TYPE;
        HRESULT result = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device_, nullptr, nullptr);
        // The encoder has threads of its own.
        ComPtr<ID3D10Multithread> threads;
        if (SUCCEEDED(result)) result = device_.As(&threads);
        if (FAILED(result)) return result;
        threads->SetMultithreadProtected(TRUE);

        UINT token = 0;
        result = MFCreateDXGIDeviceManager(&token, &manager_);
        if (SUCCEEDED(result)) result = manager_->ResetDevice(device_.Get(), token);
        return SUCCEEDED(result) ? transform_->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(manager_.Get())) : result;
    }

    HRESULT Encoder::Start(const Format& format, int framesPerKey, IDXGIAdapter* adapter) {
        HRESULT result = source_->ActivateObject(IID_PPV_ARGS(&transform_));
        if (FAILED(result)) return result;
        ComPtr<IMFAttributes> attributes;
        UINT32 besideCaller = FALSE;
        if (SUCCEEDED(transform_->GetAttributes(&attributes))) attributes->GetUINT32(MF_TRANSFORM_ASYNC, &besideCaller);
        if (besideCaller) {
            result = attributes->SetUINT32(MF_TRANSFORM_ASYNC_UNLOCK, TRUE);
            if (SUCCEEDED(result)) result = transform_.As(&events_);
            if (FAILED(result)) return result;
        }

        if (adapter && FAILED(result = UseDevice(adapter, attributes.Get()))) return result;

        // A steady rate, so the file's size can be told ahead.
        transform_.As(&settings_);
        Set(settings_.Get(), CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_CBR);
        Set(settings_.Get(), CODECAPI_AVEncCommonMeanBitRate, format.bitsPerSecond);
        Set(settings_.Get(), CODECAPI_AVEncMPVGOPSize, static_cast<UINT32>(framesPerKey));

        ComPtr<IMFMediaType> encoded;
        result = MakeType(MFVideoFormat_H264, format, encoded);
        if (SUCCEEDED(result)) result = encoded->SetUINT32(MF_MT_AVG_BITRATE, format.bitsPerSecond);
        if (SUCCEEDED(result)) result = encoded->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        if (SUCCEEDED(result)) result = transform_->SetOutputType(0, encoded.Get(), 0);
        ComPtr<IMFMediaType> pictures;
        if (SUCCEEDED(result)) result = MakeType(MFVideoFormat_NV12, format, pictures);
        if (SUCCEEDED(result)) result = pictures->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(format.width));
        if (SUCCEEDED(result)) result = transform_->SetInputType(0, pictures.Get(), 0);
        if (SUCCEEDED(result)) result = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
        if (SUCCEEDED(result)) result = transform_->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
        return result;
    }

    ComPtr<IMFSample> Encoder::SampleOfTexture(const Input& input) {
        auto& texture = opened_[input.picture.texture];
        if (!texture && FAILED(device_->OpenSharedResource(input.picture.texture, IID_PPV_ARGS(&texture)))) return nullptr;
        ComPtr<IMFMediaBuffer> buffer;
        ComPtr<IMF2DBuffer> picture;
        DWORD bytes = 0;
        if (FAILED(MFCreateDXGISurfaceBuffer(__uuidof(ID3D11Texture2D), texture.Get(), 0, FALSE, &buffer)) || FAILED(buffer.As(&picture)) || FAILED(picture->GetContiguousLength(&bytes))) return nullptr;
        buffer->SetCurrentLength(bytes);

        ComPtr<IMFTrackedSample> tracked;
        ComPtr<IMFSample> sample;
        if (FAILED(MFCreateTrackedSample(&tracked)) || FAILED(tracked.As(&sample)) || FAILED(sample->AddBuffer(buffer.Get()))) return nullptr;
        if (FAILED(tracked->SetAllocator(Microsoft::WRL::Make<LetGo>(input.picture.owner).Get(), nullptr))) return nullptr;
        SetTime(sample.Get(), input.frame, format_.framesPerSecond);
        return sample;
    }

    HRESULT Encoder::Give(const Input& input) {
        const Rows rows{input.picture.rows, input.picture.rowPitch, static_cast<DWORD>(format_.width), static_cast<DWORD>(format_.height) * 3 / 2};
        const auto sample = input.picture.texture ? SampleOfTexture(input) : SampleOf(rows, input.frame, format_.framesPerSecond);
        if (!sample) return E_OUTOFMEMORY;
        if (input.key) Set(settings_.Get(), CODECAPI_AVEncVideoForceKeyFrame, 1);
        return transform_->ProcessInput(0, sample.Get(), 0);
    }

    HRESULT Encoder::TakeOne(const Encoded& encoded) {
        MFT_OUTPUT_STREAM_INFO info{};
        HRESULT result = transform_->GetOutputStreamInfo(0, &info);
        if (FAILED(result)) return result;
        ComPtr<IMFSample> room;
        if (!(info.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            ComPtr<IMFMediaBuffer> buffer;
            result = MFCreateMemoryBuffer(info.cbSize, &buffer);
            if (SUCCEEDED(result)) result = MFCreateSample(&room);
            if (SUCCEEDED(result)) result = room->AddBuffer(buffer.Get());
            if (FAILED(result)) return result;
        }

        MFT_OUTPUT_DATA_BUFFER output{};
        output.pSample = room.Get();
        DWORD status = 0;
        result = transform_->ProcessOutput(0, 1, &output, &status);
        if (output.pEvents) output.pEvents->Release();
        if (!room) room.Attach(output.pSample);
        if (result == MF_E_TRANSFORM_STREAM_CHANGE) {
            ComPtr<IMFMediaType> changed;
            result = transform_->GetOutputAvailableType(0, 0, &changed);
            return SUCCEEDED(result) ? transform_->SetOutputType(0, changed.Get(), 0) : result;
        }

        if (SUCCEEDED(result)) encoded(std::move(room));
        return result;
    }

    HRESULT Encoder::RunInTurn(const NextPicture& next, const Encoded& encoded) {
        const auto takeAll = [&] {
            HRESULT result = S_OK;
            while (SUCCEEDED(result))
                result = TakeOne(encoded);
            return result == MF_E_TRANSFORM_NEED_MORE_INPUT ? S_OK : result;
        };

        while (const auto picture = next()) {
            HRESULT result = Give(*picture);
            if (SUCCEEDED(result)) result = takeAll();
            if (FAILED(result)) return result;
        }

        const HRESULT result = transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
        return SUCCEEDED(result) ? takeAll() : result;
    }

    HRESULT Encoder::RunByEvents(const NextPicture& next, const Encoded& encoded) {
        bool ending = false;
        while (true) {
            ComPtr<IMFMediaEvent> event;
            MediaEventType kind = MEUnknown;
            HRESULT result = events_->GetEvent(0, &event);
            if (SUCCEEDED(result)) result = event->GetType(&kind);
            if (SUCCEEDED(result) && kind == MEError) result = E_FAIL;
            if (FAILED(result)) return result;

            if (kind == METransformDrainComplete) return S_OK;
            if (kind == METransformHaveOutput) {
                result = TakeOne(encoded);
            } else if (kind == METransformNeedInput && !ending) {
                const auto picture = next();
                ending = !picture;
                result = picture ? Give(*picture) : transform_->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
            }
            if (FAILED(result)) return result;
        }
    }

    bool Encoder::Run(const NextPicture& next, const Encoded& encoded) {
        return SUCCEEDED(events_ ? RunByEvents(next, encoded) : RunInTurn(next, encoded));
    }

    bool Encoder::TakesTextures() const {
        return manager_ != nullptr;
    }

    ComPtr<IMFMediaType> Encoder::Type() const {
        ComPtr<IMFMediaType> type;
        transform_->GetOutputCurrentType(0, &type);
        return type;
    }

} // namespace MatchLedger::VideoFile
