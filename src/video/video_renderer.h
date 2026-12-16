#pragma once

#include "airplay/media_control.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

extern "C" {
struct AVFrame;
struct AVBufferRef;
}

namespace ap::airplay { struct LiveSettings; }

namespace ap::video {

class HlsPlayer;
class VideoRecorder;

// RAII handle around an FFmpeg refcounted AVFrame so the
// renderer can own decoder output without copying any pixel
// data — av_frame_clone shares the underlying buffer; the
// destructor releases it back to libavcodec's pool. Move-only.
struct DecodedFrame {
    AVFrame* frame = nullptr;
    DecodedFrame() = default;
    explicit DecodedFrame(AVFrame* f) : frame(f) {}
    ~DecodedFrame();

    DecodedFrame(const DecodedFrame&)            = delete;
    DecodedFrame& operator=(const DecodedFrame&) = delete;
    DecodedFrame(DecodedFrame&& o) noexcept;
    DecodedFrame& operator=(DecodedFrame&& o) noexcept;
};

// SDL2-backed real-time renderer for the decoded iPhone mirror stream.
//
// Runs its own thread that owns an SDL_Window + SDL_Renderer + SDL_Texture
// (YUV420P / IYUV planar, uploaded via SDL_UpdateYUVTexture so the YUV →
// RGB conversion happens on the GPU — no libswscale overhead here).
//
// Producers call push_frame() from the MirrorListener thread with the Y,
// U, V planes of a freshly decoded AVFrame. Only the most recent frame is
// kept: if the renderer hasn't consumed the pending one yet, push_frame
// silently overwrites it. This bounds memory usage and keeps latency
// predictable when the decoder outpaces the display.
class VideoRenderer {
public:
    VideoRenderer();
    ~VideoRenderer();

    VideoRenderer(const VideoRenderer&)            = delete;
    VideoRenderer& operator=(const VideoRenderer&) = delete;

    // Initialise SDL, create the window at a default size, start the
    // rendering thread. Returns false on SDL failure.
    bool start(const std::string& title = "AirPlay-Windows", bool start_hidden = false);

    // Tell the thread to exit, join it, tear down SDL.
    void stop();

    // Process window activation on its owning render thread.
    void request_show() { show_requested_.store(true); }

    // Set before starting the renderer. The player must outlive the renderer.
    void set_hls_player(const HlsPlayer* player) { hls_player_ = player; }

    // Producer entry point. Copies each YUV plane into internal buffers
    // (skipping AVFrame padding via per-plane strides). Thread-safe.
    // origin_ns: optional steady_clock timestamp captured upstream
    // (typically right after the encrypted frame body finished
    // arriving over TCP). Used by the renderer to compute the
    // local-pipeline latency surfaced in the status bar.
    void push_frame(const uint8_t* y, int y_stride,
                    const uint8_t* u, int u_stride,
                    const uint8_t* v, int v_stride,
                    int width, int height,
                    int64_t origin_ns = 0);

    // Same idea but for NV12-formatted frames (one Y plane + one
    // interleaved UV plane). Used by the D3D11VA mirror decode path
    // so we can SDL_UpdateNVTexture directly and skip the
    // NV12→I420 sws conversion the previous I420-only API forced.
    // Thread-safe.
    void push_frame_nv12(const uint8_t* y,  int y_stride,
                         const uint8_t* uv, int uv_stride,
                         int width, int height,
                         int64_t origin_ns = 0);

    // Refcount-based push: take an av_frame_clone() of the
    // decoder's most recent AVFrame, drop the previous slot, and
    // hand the render thread a real FFmpeg ref. SDL upload reads
    // frame->data[i] / frame->linesize[i] directly so the YUV
    // planes never get memcpy'd between decode and upload (Codex
    // recommended optim — saves one full memcpy of the planes per
    // frame on the hot path). Single-slot semantics: if the render
    // thread hasn't consumed the previous frame yet, it's dropped
    // (latest-wins) so no backlog accumulates if the GPU is slow.
    // Thread-safe.
    void push_avframe(const AVFrame* src, int64_t origin_ns = 0);

    // Caller owns the returned FFmpeg ref. Null when D3D11 is unavailable.
    AVBufferRef* gpu_device_ref();

    // Decoded RAOP PCM, forwarded to the active MP4 recorder before SDL
    // playback. sample_count is the total number of interleaved int16 values.
    void push_audio_pcm(const int16_t* samples, int sample_count,
                        int sample_rate, int channels);

    // Account for one encrypted-mirror-frame body received. Updates
    // total payload bytes + an EMA-smoothed Mbps so the status bar
    // can show live bandwidth without the renderer having to peek
    // into the mirror listener. Thread-safe.
    void record_payload_bytes(std::size_t n);

    // Hand the renderer a JPEG blob (cover art from SET_PARAMETER with
    // Content-Type image/*). Decoded on the render thread; displayed
    // when no fresh mirror frame is arriving. Thread-safe.
    void push_cover_art(const uint8_t* jpeg, std::size_t size);

    // Push new DAAP metadata (UTF-8 strings). Re-rendered only on change.
    // Displayed over the cover art when mirror is idle. Thread-safe.
    void push_metadata(const std::string& title,
                       const std::string& artist,
                       const std::string& album);

    // Push playback progress (already converted from RTP timestamps to
    // milliseconds by the caller). total_ms == 0 hides the UI. Thread-safe.
    //
    // iOS only sends "progress:" at transitions (track start, seek,
    // pause/resume), so the renderer extrapolates between pushes using
    // the wall clock and the current rate (1.0 = playing, 0.0 = paused)
    // set via push_playback_rate.
    void push_progress(uint32_t elapsed_ms, uint32_t total_ms);

    // "rate: 1.0" / "rate: 0.0" from text/parameters. Thread-safe.
    void push_playback_rate(float rate);

    // Reset cover art, metadata and progress to the "waiting for iOS"
    // initial state. Call from the full-TEARDOWN path so a disconnected
    // session doesn't leave a stale cover + pause overlay on screen.
    // Thread-safe.
    void clear_session();

    // Call on RTSP FLUSH. Starts a ~500 ms grace window during which
    // the audio silence watchdog is NOT allowed to flip rate back to
    // playing: iOS keeps dribbling packets to flush its buffer for a
    // few hundred ms after a real pause, and those drained packets
    // used to un-pause us immediately. Rate=0 pushes still go through.
    void note_flush();
    bool in_flush_grace() const;

    // Set the idle-screen text (receiver name + IP). Displayed when
    // no mirror frame is live and no cover art is shown, i.e. when no
    // iPhone is currently streaming. Thread-safe. Call once at startup.
    void set_idle_info(const std::string& name, const std::string& ip);

    // What the overlay's DEVICES sidebar shows. Set/cleared from the
    // RTSP layer when SETUP / POST /play / TEARDOWN happen. Single
    // active session per receiver — multi-device support comes later.
    struct DeviceInfo {
        std::string peer_ip;
        std::string session_id;
        std::string kind;        // "Mirror", "HLS", "Audio"
        std::string name;        // "iPhone de Eric" — from SETUP plist
        std::string model;       // "iPhone15,3" — from SETUP plist
    };
    void set_active_device(DeviceInfo info, bool mirror_stream_configured = false);
    void clear_active_device();
    // Atomically clear only this session, leaving a newer connection intact.
    bool clear_session_if_active(const std::string& session_id);
    bool active_device_snapshot(DeviceInfo& out) const;

    // Hand the renderer a (non-owning) pointer to the user-tunable
    // settings. The OPTIONS panel reads/writes these directly so
    // resolution / HEVC toggles take effect on the next iPhone
    // /info request without a process restart.
    void set_live_settings(ap::airplay::LiveSettings* live);

    // Wire the toolbar "Disconnect" button. Invoked from the render
    // thread when the user clicks; should drop every connected
    // AirPlay client (typically Server::disconnect_clients).
    void set_audio_control_handler(std::function<void(ap::airplay::MediaCommand, uint32_t)> handler);
    void set_audio_control_available(bool available) { audio_control_available_.store(available); }
    void audio_command_finished(bool success) {
        audio_command_failed_.store(!success);
        audio_command_pending_.store(false);
    }

    void set_disconnect_handler(std::function<void()> h);

    // Set true when the user closes the window (SDL_QUIT). main() polls
    // this to fold the window close into its Ctrl-C stop path.
    bool user_closed() const { return closed_.load(); }

private:
    void run(const std::string& title, bool start_hidden);

    std::atomic<bool> running_{false};
    std::atomic<bool> show_requested_{false};
#ifdef _WIN32
    std::atomic<bool> mirror_started_{false};
#endif
    std::atomic<bool> closed_{false};
    std::thread       thread_;

    // Single-slot frame buffer (producer overwrites, consumer reads).
    // Two layouts share the same slot — `frame_is_nv12_` selects:
    //   I420  → y_buf_, u_buf_, v_buf_ (3 planes)
    //   NV12  → y_buf_, uv_buf_         (2 planes, interleaved UV)
    std::mutex                 mtx_;
    std::condition_variable    cv_;
    AVBufferRef*              gpu_device_ = nullptr;
    bool                      gpu_ready_ = false;
    std::vector<unsigned char> y_buf_;
    std::vector<unsigned char> u_buf_;
    std::vector<unsigned char> v_buf_;
    std::vector<unsigned char> uv_buf_;     // NV12 only
    int                        frame_w_{0};
    int                        frame_h_{0};
    bool                       has_frame_{false};
    bool                       frame_is_nv12_{false};
    int64_t                    frame_origin_ns_{0};
    // When the AVFrame path is in use, the latest decoder frame
    // sits here. Move-only RAII so an overwrite cleanly drops
    // the previous ref. Mutually exclusive with the y_buf_ /
    // u_buf_ / v_buf_ / uv_buf_ plane buffers above — exactly
    // one of (has_avframe_, has_frame_) is true at a time.
    DecodedFrame               slot_avframe_;
    bool                       has_avframe_{false};

    // Pending cover-art JPEG, handed over to the render thread on the
    // next tick. cleared when consumed.
    std::mutex                 cover_mtx_;
    std::vector<unsigned char> cover_jpeg_;
    bool                       cover_dirty_{false};

    std::mutex                 meta_mtx_;
    std::string                meta_title_;
    std::string                meta_artist_;
    std::string                meta_album_;
    bool                       meta_dirty_{false};

    // Idle screen: "<name>\n<ip>\nEn attente d'AirPlay" rendered when
    // there's nothing else to show. Set once at startup so we can
    // read without a mutex hop in the render loop; protected by
    // meta_mtx_ for the rare reconfigure.
    std::string                idle_name_;
    std::string                idle_ip_;
    bool                       idle_dirty_{true};

    // Progress is polled by the render thread every frame; atomics are
    // sufficient (the two are read independently but both change together
    // and a slightly stale pair produces no visible glitch).
    std::atomic<uint32_t>      progress_elapsed_ms_{0};
    std::atomic<uint32_t>      progress_total_ms_{0};
    // steady_clock::now() as nanoseconds since epoch, sampled at the
    // most recent push_progress so the render thread can extrapolate
    // forward until the next push arrives.
    std::atomic<int64_t>       progress_pushed_at_ns_{0};
    // Playing (true) advances the extrapolated elapsed; paused (false)
    // freezes it. Toggled by rate: 1.0 / rate: 0.0.
    std::atomic<bool>          playing_{true};

    // When set, the render thread drops the cover texture on the next
    // tick. Used by clear_session() so TEARDOWN wipes the "last track"
    // cover without needing a cover_mtx_ hop.
    std::atomic<bool>          clear_cover_requested_{false};

    // steady_clock nanoseconds until which the silence watchdog is
    // forbidden from pushing rate=1. Set by note_flush().
    std::atomic<int64_t>       flush_grace_until_ns_{0};

    // The currently-streaming device, if any. Set from RTSP threads;
    // read from the render thread on every overlay frame. Single slot
    // (single-iPhone assumption).
    mutable std::mutex         device_mtx_;
    DeviceInfo                 device_;
    bool                       has_device_{false};
#ifdef _WIN32
    bool                       mirror_started_for_device_{false};
#endif

    // Live stats sampled in push_frame so the status bar can report
    // the actual stream rate (not just the renderer's wall-clock fps).
    // EMA on the inter-frame interval gives a smooth-but-responsive
    // number; total counter is monotonic for sanity.
    std::atomic<float>         video_fps_ema_{0.0f};
    std::atomic<int64_t>       last_push_ns_{0};
    std::atomic<int>           video_w_seen_{0};
    std::atomic<int>           video_h_seen_{0};
    std::atomic<uint64_t>      frames_total_{0};
    std::atomic<uint64_t>      avframes_replaced_{0};

    // Bandwidth accounting for the mirror payload. Updated from
    // record_payload_bytes() — the mirror listener calls it once
    // per encrypted-frame body read.
    std::atomic<uint64_t>      payload_bytes_total_{0};
    std::atomic<float>         payload_mbps_ema_{0.0f};
    std::atomic<int64_t>       last_payload_ns_{0};

    // Local-pipeline latency: t_present - t_origin (origin tagged
    // upstream when the encrypted frame body finished arriving).
    // EMA-smoothed for status bar readability.
    std::atomic<float>         pipeline_latency_ms_ema_{0.0f};

    // Non-owning pointer to the shared user-tunable settings; read
    // and written on the render thread (the only place ImGui UI
    // runs), but the underlying fields are atomic so the RTSP
    // server thread reads cleanly from /info handlers.
    ap::airplay::LiveSettings* live_settings_ = nullptr;
    const HlsPlayer* hls_player_ = nullptr;

    // Set from main(); invoked from the render thread on toolbar
    // "Disconnect" click. Empty by default so missing wiring is
    // a silent no-op rather than a crash.
    std::function<void()>      disconnect_handler_;
    std::function<void(ap::airplay::MediaCommand, uint32_t)> audio_control_handler_;
    std::atomic<bool> audio_control_available_{false};
    std::atomic<bool> audio_command_pending_{false};
    std::atomic<bool> audio_command_failed_{false};

    // MP4 writer. Encoding runs on its own bounded worker queue so recording
    // cannot add latency to mirror decode/render.
    std::unique_ptr<VideoRecorder> recorder_;
};

} // namespace ap::video
