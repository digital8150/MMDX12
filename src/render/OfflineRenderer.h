#pragma once
// Offline ("non-real-time") GI renderer for high-quality stills and videos. Independent of the
// real-time graphics settings and without quality options: it always renders at the maximum.
//
// Light transport (shaders/offline_gi.hlsl): brute-force path tracing (no caches, up to 12 bounces,
// next-event estimation at every vertex) with adaptive sampling: each pixel stops when its
// perceptual error is below kOfflineErrorThreshold, between minSamples and maxSamples. Thin-lens
// depth of field focused on FrameView::focusDistance and motion blur (180 degree shutter: every
// iteration rebuilds the character geometry and camera at its own shutter time from the previous
// and current pose). Characters keep the MMD toon key light with GI fill. MMD outlines come from a
// raster inverted-hull layer drawn per iteration with the same camera (shaders/offline_edge.hlsl)
// and averaged. shaders/offline_post.hlsl denoises, adds bloom, composites the outlines and grades
// into an sRGB RGBA8 image.
//
// Per image (Renderer::BeginOffline, then Renderer::RenderOffline once per app frame):
//   Begin   TLAS for the pose uploaded this frame, clears
//   Prepass (job.prepass) the irradiance cache, Cinema 4D style: kOfflinePrepassLevels passes of
//           screen-grid indirect-irradiance samples (512 multi-bounce gather paths each), coarse to
//           fine and adaptive (only where geometry or irradiance changes), one pass per frame,
//           displayed as the cache-lit scene with the sample points as white dots, then smoothed.
//           The render takes indirect diffuse at camera hits from it (brute force where it has
//           no matching surface); direct light, reflections, DoF and motion blur stay per pixel
//   Render  iterations (one sample per active pixel each; geometry/outlines at the iteration's
//           shutter time) until converged or maxSamples; the first frames run 1, 2, 3 ... iterations
//           so the preview visibly refines from noise
//   Done    CSDenoise x3, optional volumetric light (offline_volumetric.hlsl), bloom (soft glow or FFT
//           convolution), CSFinalize -> final image; Renderer::ReadOfflineImage copies it.
//           Shader packs (job.effects, PackEffectPass::RunOffline): the pre-bloom share runs on the lit HDR
//           image (CSLitCompose: albedo, volumetric light and outlines composed in) before the bloom, which
//           then reads the effect's output; the post share runs on the final sRGB image
// Work is split across app frames with a GPU-time budget so the UI stays responsive and no
// command list runs long enough to trigger a TDR. Between frames the preview shows the running
// accumulation (raw, with outlines).
#include "render/RenderPass.h"
#include "render/RenderTypes.h"
#include "render/ShaderInterop.h"
#include "render/ShaderPack.h"
#include <atomic>
#include <filesystem>
#include <memory>
#include <vector>

namespace mmdx {

class RtScene;
struct ImageRGBA8;

// Fixed output formats: stills and videos in 4K UHD, videos at 60 fps.
inline constexpr uint32_t kOfflineStillWidth = 3840, kOfflineStillHeight = 2160;
inline constexpr uint32_t kOfflineVideoWidth = 3840, kOfflineVideoHeight = 2160;
inline constexpr uint32_t kOfflineVideoFps = 60;
inline constexpr uint32_t kOfflineStillMinSamples = 128, kOfflineStillMaxSamples = 2048;
inline constexpr uint32_t kOfflineVideoMinSamples = 128, kOfflineVideoMaxSamples = 1024;
inline constexpr float kOfflineErrorThreshold = 0.004f;  // standard error of perceptual luminance (~1/255)

inline constexpr uint32_t kOfflinePrepassLevels = 6;

enum class OfflinePhase : uint8_t { Idle = 0, Prepass, Render, Done };

// Debug view of the finished image (CLI --offline-debug, never persisted). CSFinalize writes it in place of the graded
// image; every view except Raw skips the bloom, the outlines, the vignette and the effect stack.
//   Raw      the accumulated radiance without CSDenoise, through the normal bloom / grade (compare with the final image)
//   Samples  samples each pixel took as a heat map (blue = minSamples, red = maxSamples)
//   Error    the pixel's standard error over the job's threshold (blue = 0, green = at the threshold, red = 4x)
//   Albedo   the mean primary albedo the denoiser demodulates with
//   Normal   the guide normal of sample 0 (world space, * 0.5 + 0.5); black = no guide (sky)
enum class OfflineDebug : uint8_t { None = 0, Raw, Samples, Error, Albedo, Normal };

struct OfflineJobDesc {
    uint32_t width = kOfflineStillWidth, height = kOfflineStillHeight;
    uint32_t minSamples = kOfflineStillMinSamples, maxSamples = kOfflineStillMaxSamples;
    bool prepass = true;     // irradiance cache prepass (the render's indirect diffuse); false: brute force
    // Adaptive sampling stop (standard error of perceptual luminance). 0 = every pixel takes
    // maxSamples (fixed workload, the render benchmark).
    float errorThreshold = kOfflineErrorThreshold;
    uint32_t prepassRays = 512;   // multi-bounce gather paths per irradiance cache sample
    uint32_t maxBounces = 12;     // path depth of the render (1..12)
    // GPU-time budget of one app frame's share of work (ms). The viewport preview uses a small value.
    float frameBudgetMs = 90.0f;
    // Post effects (applied once the image has converged; the preview shows the plain image).
    bool bloom = true;
    bool bloomConvolution = false;   // FFT convolution bloom with the starburst kernel instead of the soft glow
    float bloomIntensity = 0.35f;    // RenderSettings::bloomIntensity
    float bloomThreshold = 1.1f;     // RenderSettings::bloomThreshold
    BloomLook bloomLook;             // RenderSettings::bloomLook
    // The rest of the project's / play mode's screen look (RenderSettings of the same names).
    bool drawEdges = true;
    float exposure = 1.0f;
    float lutIntensity = 0.0f;       // 0 = no colour LUT
    const Texture* lut = nullptr;    // the 32^3 strip (Renderer::BeginOffline fills it; the renderer owns it)
    bool volumetric = false;         // sun shafts + spotlight cones, sun shadowed with ray queries
    float volumetricDensity = 1.0f;  // 0.25 .. 4
    // S9c: true = the GI paths compute the medium (full: every path segment travels through the haze, the
    // single-scatter pass does not run); false = the single-scatter pass only (Single, as before S9c).
    bool volumetricFull = true;
    // S9: the fog's Henyey-Greenstein anisotropy; -1 = the built-in constants (sun 0.55, punctual 0.3).
    float volumetricAnisotropy = -1.0f;
    // Thin-lens depth of field focused on FrameView::focusDistance; the lens radius scales with dofAperture and
    // FrameView::apertureScale. Off: a pinhole camera (everything sharp). The render benchmark keeps the defaults.
    bool dof = true;
    float dofAperture = 1.0f;        // 0.2 .. 3 (1 = the original lens)
    // The shader packs' effect stack (RenderSettings::packEffects of the real-time frame); empty = no effects.
    std::vector<EffectStackEntry> effects;
    // M5b: the MME post effects (RenderSettings::mmeEffects of the renderer when the job was created); run after the
    // pack post effects on the sRGB image (MmePostPass::RunOffline). Empty = no effects.
    std::vector<MmeEffectEntry> mmeEffects;
    float effectDt = 0.0f;           // >0: dt in seconds (1/fps for video)
    float sceneTime = 0.0f;          // the rendered frame's scene / timeline seconds (effect time)
    bool still = false;              // true for still renders (state pass runs 64 times)
    bool effectReset = false;        // reset effect state (first frame, cut)
    // Transparent-background export (P2.3): primary camera-ray misses output the background override colour
    // (no bloom, straight alpha 0) and CSFinalize writes the pixel's coverage into the alpha channel, giving a
    // straight RGBA8 image for ReadOfflineImage(out, true). Off = today's opaque image.
    bool exportAlpha = false;
    OfflineDebug debugView = OfflineDebug::None;   // CLI --offline-debug
    uint32_t lightDebugOff = 0;                    // kLightOff* classes switched off (CLI --light-debug); 0 = all on
    // Absolute-frame determinism (Team Render): when hasFrameSeed is true, per-frame RNG seeds derive from
    // frameSeed instead of the process-local Begin() counter.
    bool hasFrameSeed = false;
    uint32_t frameSeed = 0;
    // Team Render: each sample's seed comes from its sample number, not from the running dispatch counter, which
    // depends on how many samples this GPU takes per batch (two workers would draw different noise).
    bool stableSampleSeeds = false;
};

struct OfflineProgress {
    OfflinePhase phase = OfflinePhase::Idle;
    uint32_t width = 0, height = 0;
    uint32_t prepassStep = 0, prepassSteps = 0;  // prepass passes done / planned
    uint32_t samples = 0;                     // render iterations done (samples per active pixel)
    uint32_t minSamples = 0, maxSamples = 0;
    float activeFraction = 1.0f;              // pixels still sampling, from the latest counter readback
    float fraction = 0.0f;                    // 0..1 estimate for this image (1 when Done)
};

// Owned by Renderer (created in Renderer::Initialize when ray tracing is supported). All entry
// points are called by Renderer, which binds ctx.SrvHeap() and rewinds `transient` first.
class OfflineRenderer {
public:
    OfflineRenderer();
    ~OfflineRenderer();
    OfflineRenderer(const OfflineRenderer&) = delete;
    OfflineRenderer& operator=(const OfflineRenderer&) = delete;

    // Compiles offline_gi.hlsl / offline_post.hlsl (ComputePipeline) and offline_edge.hlsl (FXC
    // raster PSOs), creates the upload/readback buffers.
    // False (logged) on any failure.
    // `cancel` (optional): checked before each slow shader; once set, Initialize returns false (the background creation
    // stops at app shutdown instead of compiling the rest while the app waits).
    bool Initialize(Dx12Context& ctx, const std::filesystem::path& shaderDir, const std::atomic<bool>* cancel = nullptr);
    void Shutdown();  // the GPU must be idle

    // S8a: the emissive-triangle pick table of one image (Renderer::BuildEmissiveTable over the RtScene geometry
    // table); Begin uploads it. triCount 0 = the image has no emitters.
    struct EmissiveTable {
        const GpuEmissiveTri* tris = nullptr;
        uint32_t triCount = 0;
        const float* cdf = nullptr;
        const uint32_t* base = nullptr;
        uint32_t baseCount = 0;
    };

    // Starts a new image and records this frame's first share of work. The GPU must be idle (the
    // Renderer waits) and `rt` must already be built for view.models in `cmd`. With
    // view.motionBlur the models' previous ring entry (frame - 1) must hold the shutter-open pose. `sc` was filled for
    // job.width x job.height without jitter; `lights` holds `lightCount` entries. `frame` is
    // ctx.FrameNumber() (bone/morph ring entry for the outline pass).
    // S7a: `lightCdf` (lightCdfCount floats, the normalised inclusive pick CDF) is the image's light distribution
    // (Renderer::FillLightCdf); SceneConstants::lightCdfParams must already point at LightCdfSrv().
    // S8a: `emissive` (the emissive-triangle pick table of the built RtScene, Renderer::BuildEmissiveTable) is uploaded
    // with the image's constants and bound through the bindless buffer table; SceneConstants::emissiveParams must
    // already point at EmissiveSrv() (x = -1 when triCount is 0).
    void Begin(ID3D12GraphicsCommandList* cmd, TransientDescriptors& transient, const BuiltinTextures* builtin,
               RtScene& rt, const FrameView& view, const SceneConstants& sc, const GpuLight* lights,
               uint32_t lightCount, const float* lightCdf, uint32_t lightCdfCount, const GpuFogVolume* fogVolumes,
               uint32_t fogVolumeCount, const OfflineJobDesc& job, uint64_t frame,
               const EmissiveTable& emissive = {}, MmeRuntime* mme = nullptr, MmeSkin* mmeSkin = nullptr,
               const GpuGobo* gobos = nullptr);
    // Records this frame's share of work (no-op when Idle or Done).
    // The world-pack simulation of the offline images (its own instance, apart from the real-time passes).
    class WorldPass* Worlds();

    void Render(ID3D12GraphicsCommandList* cmd, TransientDescriptors& transient, const BuiltinTextures* builtin,
                RtScene& rt);
    // Draws the current image (preview or final) fitted into `area` (x, y, w, h in back-buffer pixels), cleared to
    // black around it. Leaves the back buffer RTV bound with a full-window viewport/scissor (the Renderer::Render
    // contract for UI drawing). Writes the image rectangle to rect[4].
    void Present(ID3D12GraphicsCommandList* cmd, TransientDescriptors& transient, float rect[4], const float area[4]);

    const OfflineProgress& Progress() const { return progress_; }
    void Cancel();  // phase -> Idle; resources are kept for the next job
    // Copies the final image (phase Done) into `out` (RGBA8, opaque). Waits for the GPU; must be
    // called outside frame recording. preserveAlpha: keep the coverage alpha (job.exportAlpha) and
    // un-premultiply the colour, giving straight RGBA8 for a transparent export.
    bool ReadImage(ImageRGBA8& out, bool preserveAlpha = false);
    // S7a: the heap index of the raw ByteAddressBuffer SRV holding this renderer's light CDF (for
    // SceneConstants::lightCdfParams.x): the shaders read it through the bindless buffer table. DescriptorHeap::kInvalid
    // before Initialize.
    uint32_t LightCdfSrv() const;
    // S7b: the heap index of the raw ByteAddressBuffer SRV holding this renderer's gobo table (for
    // SceneConstants::goboParams.x); DescriptorHeap::kInvalid before Initialize.
    uint32_t GoboSrv() const;
    // S8a: the heap indices of this renderer's emissive-triangle pick table (triangle list, CDF, per-geometry base), for
    // SceneConstants::emissiveParams; DescriptorHeap::kInvalid before Initialize.
    struct EmissiveSrvs {
        uint32_t tris = 0xFFFFFFFFu;
        uint32_t cdf = 0xFFFFFFFFu;
        uint32_t base = 0xFFFFFFFFu;
    };
    EmissiveSrvs EmissiveSrv() const;

private:
    struct Impl;    std::unique_ptr<Impl> impl_;
    OfflineProgress progress_;
};

} // namespace mmdx
