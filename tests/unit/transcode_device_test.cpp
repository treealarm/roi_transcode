// A hardware encoder fed by the decoder in front of it: the frames have to stay on the GPU,
// for the production path (HEVC Main to H.264) as well as H.264 to H.264.
//
// Transcoder hands its decoder the device the encoder names (VideoEncoder::HardwareDevice).
// For VA-API and NVENC that is the encoder's own; for QSV it is the device QSV runs on top of,
// because no decoder decodes into QSV surfaces, and the encoder maps every decoded frame into
// its own pool. Both halves go wrong quietly -- the decode falls back to the CPU, or each frame
// comes down to system memory and goes up again -- and the stream still comes out right. So
// what is checked is the cost -- the decoder reports hardware and nothing was uploaded --
// and then the picture: each frame decoded back from the output has its edge where that
// frame's input had it, which a frame mapped from the wrong surface would not.
//
// Needs the hardware. A backend that will not open on this machine is skipped and says why;
// one that opens has to pass. A source the device has no hardware decoder for is skipped as
// well -- the zero-copy path cannot exist without one -- after its output is still checked for
// the right pictures, since a software decode feeding a hardware encoder is a supported path.

#include "sample_stream.h"

#include "ta_roienc/access_unit_sink.h"
#include "ta_roienc/decoder.h"
#include "ta_roienc/transcoder.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <vector>

using namespace ta_roienc;

#define CHECK(cond)                                                            \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "fail %s:%d: %s\n", __FILE__, __LINE__,       \
                #cond);                                                        \
            std::exit(1);                                                      \
        }                                                                      \
    } while (0)

namespace {

// Large enough for every hardware encoder's minimum picture size, and a multiple of the
// 16-pixel macroblock so that no backend pads it.
constexpr int32_t kWidth = 320;
constexpr int32_t kHeight = 240;
constexpr int64_t kFrames = 30;

/// How far from the edge a pixel is read, on each side: past the ringing a coarse
/// quantiser leaves along it.
constexpr int64_t kEdgeMargin = 4;

class Collecting final : public AccessUnitSink {
public:
    struct Unit {
        std::vector<uint8_t> bytes;
        int64_t pts = kNoTimestamp;
        int64_t dts = kNoTimestamp;
        bool key = false;
    };

    void on_start(const SourceInfo& info) override
    {
        extradata.assign(info.extradata.begin(), info.extradata.end());
    }
    void on_access_unit(const AccessUnit& unit) override
    {
        const std::span<const uint8_t> bytes = unit.payload.bytes();
        units.push_back(Unit{std::vector<uint8_t>(bytes.begin(), bytes.end()),
            unit.pts, unit.dts, unit.key_frame});
    }
    std::vector<uint8_t> extradata;
    std::vector<Unit> units;
};

/// Whether a decoded frame shows frame `index` of the sample: dark just left of its edge and
/// bright just right of it, read on the middle row.
bool shows_frame(const Picture& frame, int64_t index)
{
    const LayerView luma = frame.shared()->plane(0);
    const std::span<uint8_t> row = luma.row(kHeight / 2);
    const int64_t edge = sample_stream::edge_column(kWidth, index);
    constexpr int kMiddle = (sample_stream::kDark + sample_stream::kBright) / 2;
    const auto at = [&row](int64_t col) { return static_cast<int>(row[static_cast<std::size_t>(col)]); };
    const int64_t dark = edge - kEdgeMargin;
    const int64_t bright = std::max<int64_t>(edge + kEdgeMargin, 0);
    return (dark < 0 || at(dark) < kMiddle) && (bright >= kWidth || at(bright) > kMiddle);
}

/// Decodes the session's output on the CPU and counts the frames that show the right picture.
int64_t frames_in_place(const Collecting& out)
{
    VideoDecoder decoder;
    CHECK(decoder.Opened(SourceCodec::H264, out.extradata, DecodeDevice::Cpu()).ok());
    int64_t index = 0;
    int64_t right = 0;
    bool reported = false;
    const auto check = [&](const Picture& frame, const DecodedPictureInfo&) {
        if (shows_frame(frame, index)) {
            ++right;
        } else if (!reported) {
            reported = true;
            const LayerView luma = frame.shared()->plane(0);
            const std::span<uint8_t> row = luma.row(kHeight / 2);
            int64_t first_bright = 0;
            constexpr int kMiddle = (sample_stream::kDark + sample_stream::kBright) / 2;
            while (first_bright < kWidth && row[static_cast<std::size_t>(first_bright)] < kMiddle) {
                ++first_bright;
            }
            const int64_t edge = sample_stream::edge_column(kWidth, index);
            const auto at = [&row](int64_t col) {
                return col >= 0 && col < kWidth
                    ? static_cast<int>(row[static_cast<std::size_t>(col)])
                    : -1;
            };
            std::fprintf(stderr,
                "output %lld: expected edge %lld, first bright col %lld, "
                "dark px %d, bright px %d; %zu unit(s):",
                static_cast<long long>(index), static_cast<long long>(edge),
                static_cast<long long>(first_bright), at(edge - kEdgeMargin),
                at(std::max<int64_t>(edge + kEdgeMargin, 0)), out.units.size());
            for (const Collecting::Unit& u : out.units) {
                std::fprintf(stderr, " [pts=%lld dts=%lld key=%d %zuB]",
                    static_cast<long long>(u.pts), static_cast<long long>(u.dts),
                    u.key ? 1 : 0, u.bytes.size());
            }
            std::fprintf(stderr, "\n");
        }
        ++index;
    };
    for (const Collecting::Unit& unit : out.units) {
        CHECK(decoder.Push(unit.bytes, Stamp{index, Ratio{1, 25}}, check).ok());
    }
    CHECK(decoder.Flush(check).ok());
    CHECK(index == static_cast<int64_t>(out.units.size()));
    return right;
}

void stays_on_the_gpu(Engine engine, const char* name, SourceCodec source, const char* source_name,
    const std::vector<std::vector<uint8_t>>& input)
{
    TranscoderOptions p;
    p.width = kWidth;
    p.height = kHeight;
    p.time_base_num = 1;
    p.time_base_den = 25;
    p.codec = source;
    p.settings.encoder = engine;
    p.settings.codec = Coding::H264;
    // No hardware backend carries SEI, and asking would be answered with a fallback.
    p.settings.metadata.bitstream_sei = false;

    Collecting sink;
    std::unique_ptr<Transcoder> session;
    try {
        session = std::make_unique<Transcoder>(p, &sink);
    } catch (const std::exception& e) {
        std::printf("  skip  %-15s %-4s -> h264  %s\n", name, source_name, e.what());
        return;
    }
    CHECK(session->engine_used() == engine);

    for (std::size_t i = 0; i < input.size(); ++i) {
        session->submit(input[i], Regions{}, static_cast<int64_t>(i));
    }
    const Outcome r = session->finish();

    if (const char* dump = std::getenv("TA_ROIENC_TEST_DUMP"); dump && *dump) {
        const std::filesystem::path dir = std::filesystem::path(dump) / name;
        std::filesystem::create_directories(dir);
        if (FILE* f = std::fopen((dir / "extradata.bin").string().c_str(), "wb")) {
            std::fwrite(sink.extradata.data(), 1, sink.extradata.size(), f);
            std::fclose(f);
        }
        for (std::size_t i = 0; i < sink.units.size(); ++i) {
            char file[64];
            std::snprintf(file, sizeof(file), "unit-%02zu.bin", i);
            if (FILE* f = std::fopen((dir / file).string().c_str(), "wb")) {
                std::fwrite(sink.units[i].bytes.data(), 1, sink.units[i].bytes.size(), f);
                std::fclose(f);
            }
        }
    }

    const int64_t submitted = static_cast<int64_t>(input.size());
    const int64_t units = static_cast<int64_t>(sink.units.size());
    // Checked by picture, in the order the pictures come out: frame i of the output has to
    // show frame i of the input, which a reordered or mismatched frame does not.
    const int64_t in_place = frames_in_place(sink);
    if (r.decoder_hardware.empty()) {
        std::printf("  skip  %-15s %-4s -> h264  no hardware %s decode on this device: "
                    "%lld frames, %lld uploaded, %lld converted, %lld units, "
                    "%lld pictures right\n",
            name, source_name, source_name, static_cast<long long>(r.frames),
            static_cast<long long>(r.frames_uploaded), static_cast<long long>(r.frames_converted),
            static_cast<long long>(units), static_cast<long long>(in_place));
        CHECK(r.frames == submitted);
        CHECK(units == submitted);
        CHECK(in_place == units);
        return;
    }
    std::printf("  %-4s  %-15s %-4s -> h264  decoded on '%s', %lld frames, %lld uploaded, "
                "%lld converted, %lld units, %lld pictures right\n",
        r.frames_uploaded == 0 && units == submitted && in_place == units ? "ok" : "FAIL",
        name, source_name, r.decoder_hardware.c_str(), static_cast<long long>(r.frames),
        static_cast<long long>(r.frames_uploaded), static_cast<long long>(r.frames_converted),
        static_cast<long long>(units), static_cast<long long>(in_place));
    // Every frame submitted came out, which is what says the mapped frames encoded rather
    // than being dropped.
    CHECK(r.frames == submitted);
    CHECK(units == submitted);
    CHECK(in_place == units);
    CHECK(r.frames_uploaded == 0);
    CHECK(r.frames_converted == 0);
}

} // namespace

int main()
{
    const std::vector<std::vector<uint8_t>> h264 =
        sample_stream::annex_b_h264(kWidth, kHeight, kFrames);
    const std::vector<std::vector<uint8_t>> hevc =
        sample_stream::annex_b_hevc(kWidth, kHeight, kFrames);
    const struct {
        Engine engine;
        const char* name;
    } engines[] = {
        {Engine::IntelOneVpl, "qsv"},
        {Engine::Vaapi, "vaapi"},
        {Engine::Nvenc, "nvenc"},
        {Engine::MediaFoundation, "mediafoundation"},
    };
    for (const auto& e : engines) {
        stays_on_the_gpu(e.engine, e.name, SourceCodec::H264, "h264", h264);
        stays_on_the_gpu(e.engine, e.name, SourceCodec::H265, "hevc", hevc);
    }
    return 0;
}
