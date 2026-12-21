// Media Foundation through libavcodec's h264_mf / hevc_mf -- Windows' own encoder framework.
//
// Each GPU driver installs a hardware MFT that Media Foundation enumerates, so this reaches
// whatever hardware the machine has without linking a vendor SDK. libavcodec loads mfplat
// dynamically and picks the MFT; the frames it is handed stay on the Direct3D 11 device the
// decoder in front of it also uses.
//
// Nothing of the hardware path is on by default in libavcodec's wrapper: without
// hw_encoding it enumerates synchronous software MFTs and encodes on the CPU, and the stream
// looks exactly like one from a hardware encoder. So the option is set here and a machine
// where it does not yield an encoder that actually encodes declines.
//
// It takes no regions: libavcodec's mfenc builds each IMFSample from the frame's planes
// without reading AVRegionOfInterest, so the capabilities say so and the caller is steered to
// a backend that applies them instead of having them silently ignored. For the same reason
// it holds the bitrate target with the MFT's own rate control rather than the outer loop's
// region-carried QP offsets.

#include "engine/common/av_hw_device.h"
#include "engine/common/bitrate_control.h"
#include "engine/common/engine_common.h"
#include "effort.h"

#include <algorithm>
#include <cstdint>
#include <string>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
}

namespace ta_roienc {

namespace {

/// The D3D11 upload pool grows one texture at a time, for the reason the NVENC backend gives:
/// a preallocated pool means one texture array, and D3D11 refuses an NV12 array of more than
/// two textures with no bind flags (E_INVALIDARG on a GTX 1050 Ti). The frames this pool
/// hands out are the same ones the decoder produces and the MFT reads.
constexpr int kUploadPoolD3d11 = 0;

/// The crf the library speaks is a quantiser; Media Foundation's software quality mode is
/// read directly from AVEncVideoEncodeQP, which libavcodec's mfenc fills from
/// avctx->global_quality -- and only when that is positive, so zero is not a request it can
/// carry. One is the top of the quantiser scale, which is what crf zero means on the other
/// backends anyway.
int quantiser_for(int32_t crf) noexcept
{
    return std::max(crf, 1);
}

class MediaFoundationEngine final : public LibavEngine {
public:
    Engine kind() const override { return Engine::MediaFoundation; }

    EngineAbilities GetCapabilities(const AbilityQuery& query) const override
    {
        EngineAbilities c;
        c.h264 = true;
        c.h265 = true;
        // The MFT holds the target with its own rate control. Without regions there is
        // nothing a constant quantiser would keep that VBR gives up, as on NVENC.
        c.native_bitrate = true;
        if (query.codec == Coding::H265) {
            const auto ten = backend_common::query_ten_bit("hevc_mf");
            c.main10 = ten.main10;
            c.p010_input = ten.p010_input;
        }
        return c;
    }

    /// A hardware MFT can open and then fail on its first sample -- on a device it does not
    /// belong to, or on textures it cannot read -- and then every frame fails the same way.
    /// One encoded frame is what tells an encoder that works from one that merely opened.
    bool NeedsProbe() const override { return true; }

    const char* codec_name(Coding codec) const override
    {
        return codec == Coding::H264 ? "h264_mf" : "hevc_mf";
    }

    Verdict configure_context(LibavRun& out, const EngineSetup& p) const override
    {
        const AVHWDeviceType type = AV_HWDEVICE_TYPE_D3D11VA;
        const char* device_name = av_hwdevice_get_type_name(type);
        if (!hw_device_type_present(type)) {
            return Verdict::DeviceUnavailable(std::string("this FFmpeg has no ")
                + device_name + " device for Media Foundation");
        }
        // No vendor is named: the hardware MFT is whichever one the system enumerates, from
        // any GPU vendor, and the default Direct3D 11 adapter is the one it belongs to.
        // mfenc reads the device out of each frame's hw_frames_ctx, so this device is both
        // where a decoder's frames live and where an upload from system memory lands.
        if (!backend_common::open_hw_device(out.hw_device, type, nullptr)) {
            return Verdict::DeviceUnavailable(std::string("no ") + device_name
                + " device for Media Foundation: no Direct3D 11 adapter");
        }

        const bool ten_bit = p.input.pixel_layout == PixelLayout::P010;
        const AVPixelFormat surface = ten_bit ? AV_PIX_FMT_P010 : AV_PIX_FMT_NV12;
        if (ten_bit && !backend_common::query_ten_bit(codec_name(p.codec)).main10) {
            return Verdict::Unsupported(
                std::string(codec_name(p.codec)) + " in this FFmpeg has no ten-bit path");
        }
        if (!backend_common::init_hw_frames(out.hw_device, out.hw_frames, AV_PIX_FMT_D3D11,
                surface, p.input.width, p.input.height, kUploadPoolD3d11)) {
            return Verdict::DeviceUnavailable(std::string(device_name)
                + " device opened but allocates no frames");
        }
        out.enc.p->pix_fmt = AV_PIX_FMT_D3D11;
        out.enc.p->hw_frames_ctx = av_buffer_ref(out.hw_frames.p);
        out.sw_pix = surface;
        out.hw_upload = true;

        // The hardware MFT enumeration: without this the wrapper asks for a synchronous
        // software MFT and the machine encodes on its CPU under a hardware engine's name.
        av_opt_set_int(out.enc.p->priv_data, "hw_encoding", 1, 0);
        out.enc.p->compression_level = media_foundation_quality_vs_speed(p.preset);
        // No lookahead in flight; the pipeline is live.
        out.enc.p->flags |= AV_CODEC_FLAG_LOW_DELAY;

        if (p.rate_control.target_bitrate > 0) {
            const BufferPlan vbv = vbv_plan_for(p.rate_control.target_bitrate);
            out.enc.p->bit_rate = static_cast<int64_t>(vbv.bitrate_kbps) * kBitsPerKilobit;
            out.enc.p->rc_max_rate = static_cast<int64_t>(vbv.max_kbps) * kBitsPerKilobit;
            out.enc.p->rc_buffer_size = static_cast<int>(std::min<int64_t>(
                static_cast<int64_t>(vbv.buffer_kbits) * kBitsPerKilobit, INT32_MAX));
            av_opt_set(out.enc.p->priv_data, "rate_control", "pc_vbr", 0);
        } else {
            av_opt_set(out.enc.p->priv_data, "rate_control", "quality", 0);
            out.enc.p->global_quality = quantiser_for(p.crf);
        }
        return Verdict::Ok();
    }
};

} // namespace

const IEngine& media_foundation_backend()
{
    static const MediaFoundationEngine instance;
    return instance;
}

} // namespace ta_roienc
