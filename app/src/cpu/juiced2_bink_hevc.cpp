// juiced2-nx: Bink 1 (BIKi) H.265 stand-in video decoder hook (NAME.bik.hevc / NAME.bik.hevc.lz4b).
// Mirrors blur-nx / kameo-nx / rr6-nx design from docs/media-compression.md:
// - Hooks sub_82490090 (called by BinkDoFrame sub_82488ED8 after audio tracks are parsed).
// - Checks for the 10-byte A5 5A C3 RXSFDH01 tag (native or 32-bit word-swapped); untagged movies fall back to
//   __imp__sub_82490090 unchanged.
// - On Switch (RENUT_NXVIDEO): decodes H.265 through tools/switch/nxvideo (NVDEC with VIC NV12 copy & DFS clock lock,
//   or software fallback), reading frames ahead on a dedicated libnx priority-0x2C thread and boosting decode priority.
// - On PC: decodes through SDK libavcodec (AV_CODEC_ID_HEVC).
// - Writes Y -> Frame[nxt].Y, U -> Frame[nxt].cB, V -> Frame[nxt].cR in BINKFRAMEBUFFERS, updates FrameNum, marks
//   ReXGlue store cards, and returns 0.

#include <rex/cvar.h>
#include <rex/filesystem/sfd_hevc.h>
#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/system/xmemory.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#if REX_PLATFORM_SWITCH
#include <switch.h>
#if defined(RENUT_NXVIDEO)
#include "nxvideo.h"
#endif
#else
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}
#endif

REXCVAR_DEFINE_BOOL(juiced2_hevc_movies, true, "Juiced2/Media",
                    "Decode H.265 (.bik.hevc / .bik.hevc.lz4b) Bink stand-ins when tagged")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);
REXCVAR_DEFINE_BOOL(juiced2_hevc_nvdec, true, "Juiced2/Media",
                    "Switch: use NVDEC hardware decoder for H.265 movies (set false in Ryujinx for software HEVC)");
REXCVAR_DEFINE_BOOL(juiced2_hevc_log, false, "Juiced2/Media",
                    "Log Bink H.265 tag detections, opens, seeks, and decode timings");
REXCVAR_DEFINE_INT32(juiced2_hevc_decode_priority, 0x2C, "Juiced2/Media",
                     "Switch: libnx thread priority (0x2C = 44) during H.265 decode and read-ahead");
REXCVAR_DEFINE_INT32(juiced2_hevc_prefetch, 45, "Juiced2/Media",
                     "Switch: frames of compressed H.265 read ahead on background libnx thread");

namespace {

inline uint8_t* BinkHostPtr(uint8_t* base, uint32_t va) {
  if (!va) return nullptr;
#if REX_PLATFORM_SWITCH
  if (__builtin_expect(::g_rex_emu_noalias, 0) && va >= 0xA0000000u) {
    const uint32_t p = va & 0x1FFFFFFFu;
    return base + ::g_rex_emu_phys_delta_lut[::g_rex_emu_phys_view[p >> 12]] + p;
  }
#endif
  return rex::memory::GuestPtr<uint8_t*>(base, va);
}

inline uint32_t LoadBe32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

inline void StoreBe32(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v >> 24);
  p[1] = uint8_t(v >> 16);
  p[2] = uint8_t(v >> 8);
  p[3] = uint8_t(v);
}

bool TryParseTagAt(const uint8_t* p, size_t avail, uint32_t* movie_id, uint32_t* disp_idx) {
  if (avail < 10) return false;
  if (rex::filesystem::ParseSfdHevcTag(p, movie_id, disp_idx)) return true;
  if (avail >= 12) {
    uint8_t unswapped[12];
    for (int i = 0; i < 12; ++i) unswapped[i] = p[(i & ~3) | (3 - (i & 3))];
    if (rex::filesystem::ParseSfdHevcTag(unswapped, movie_id, disp_idx)) return true;
  }
  return false;
}

bool FindBinkTag(const uint8_t* p, size_t len, uint32_t* movie_id, uint32_t* disp_idx) {
  if (TryParseTagAt(p, len, movie_id, disp_idx)) return true;
  if (len >= 14 && TryParseTagAt(p + 4, len - 4, movie_id, disp_idx)) return true;
  return false;
}

#if REX_PLATFORM_SWITCH && defined(RENUT_NXVIDEO)

struct AheadFrame {
  uint32_t index = 0;
  std::vector<uint8_t> bytes;
  bool ok = false;
};

class MovieSession {
 public:
  explicit MovieSession(std::shared_ptr<const rex::filesystem::SfdHevcMovie> m)
      : movie_(std::move(m)) {
    nxv_options(1, 1, 0, nullptr);
    char why[256] = {};
    const int hw = REXCVAR_GET(juiced2_hevc_nvdec) ? 1 : 0;
    dec_ = nxv_open(NXV_HEVC, nullptr, 0, int(movie_->width), int(movie_->height), hw, why, sizeof(why));
    REXLOG_INFO("[bink_hevc] opened {} (id {}, {}x{}, {} frames): {}", movie_->name, movie_->id, movie_->width,
                movie_->height, movie_->frames.size(), why[0] ? why : (dec_ ? "ok" : "open failed"));
    StartAhead(0);
  }

  ~MovieSession() {
    StopAhead();
    if (dec_) {
      NxvStats st{};
      nxv_stats(dec_, &st);
      REXLOG_INFO("[bink_hevc] closed {}: {} frames (vic {}, cpu {}, {:.2f}/{:.2f}/{:.2f} ms send/recv/xfer)",
                  movie_->name, st.frames, st.vic_frames, st.cpu_frames,
                  st.frames ? st.send_ms / st.frames : 0.0,
                  st.frames ? st.receive_ms / st.frames : 0.0,
                  st.frames ? st.transfer_ms / st.frames : 0.0);
      nxv_close(dec_);
    }
  }

  uint32_t movie_id() const { return movie_->id; }
  uint32_t width() const { return movie_->width; }
  uint32_t height() const { return movie_->height; }

  bool Decode(uint32_t index, NxvPicture* out) {
    if (!dec_ || index >= movie_->frames.size()) return false;
    if (!have_next_ || index != next_decode_) {
      // Seek to nearest keyframe <= index.
      uint32_t kf = index;
      while (kf > 0 && !movie_->frames[kf].keyframe) --kf;
      if (have_next_ && index > next_decode_ && kf <= next_decode_) {
        kf = next_decode_;
      } else {
        nxv_flush(dec_);
        RestartAhead(kf);
      }
      for (uint32_t i = kf; i < index; ++i) {
        std::vector<uint8_t> pkt;
        if (!TakeFrame(i, &pkt)) return false;
        NxvPicture dummy{};
        if (nxv_decode(dec_, pkt.data(), int(pkt.size()), &dummy) < 0) return false;
      }
    }
    std::vector<uint8_t> pkt;
    if (!TakeFrame(index, &pkt)) return false;
    int32_t old_prio = 0x3B;
    const Result prc = svcGetThreadPriority(&old_prio, CUR_THREAD_HANDLE);
    const int32_t target_prio = REXCVAR_GET(juiced2_hevc_decode_priority);
    const bool raised = R_SUCCEEDED(prc) && old_prio > target_prio;
    if (raised) svcSetThreadPriority(CUR_THREAD_HANDLE, target_prio);
    const int rc = nxv_decode(dec_, pkt.data(), int(pkt.size()), out);
    if (raised) svcSetThreadPriority(CUR_THREAD_HANDLE, old_prio);
    if (rc <= 0) return false;
    have_next_ = true;
    next_decode_ = index + 1;
    return true;
  }

 private:
  static void AheadEntry(void* arg) { static_cast<MovieSession*>(arg)->AheadLoop(); }

  void StartAhead(uint32_t start_idx) {
    ahead_next_ = start_idx;
    ahead_stop_ = false;
    if (REXCVAR_GET(juiced2_hevc_prefetch) <= 0) return;
    static constexpr size_t kAheadStackSize = 256u * 1024u;
    const int32_t prio = REXCVAR_GET(juiced2_hevc_decode_priority);
    if (R_SUCCEEDED(threadCreate(&ahead_thread_, &AheadEntry, this, nullptr, kAheadStackSize, prio, -2))) {
      ahead_created_ = true;
      threadStart(&ahead_thread_);
    }
  }

  void StopAhead() {
    if (!ahead_created_) return;
    {
      std::lock_guard<std::mutex> lk(ahead_mtx_);
      ahead_stop_ = true;
    }
    ahead_cv_.notify_all();
    threadWaitForExit(&ahead_thread_);
    threadClose(&ahead_thread_);
    ahead_created_ = false;
    ahead_q_.clear();
  }

  void RestartAhead(uint32_t start_idx) {
    StopAhead();
    StartAhead(start_idx);
  }

  void AheadLoop() {
    const size_t cap = size_t(std::max<int32_t>(1, REXCVAR_GET(juiced2_hevc_prefetch)));
    for (;;) {
      uint32_t want = 0;
      {
        std::unique_lock<std::mutex> lk(ahead_mtx_);
        ahead_cv_.wait(lk, [&] {
          return ahead_stop_ || (ahead_q_.size() < cap && ahead_next_ < movie_->frames.size());
        });
        if (ahead_stop_ || ahead_next_ >= movie_->frames.size()) break;
        want = ahead_next_++;
      }
      AheadFrame f;
      f.index = want;
      f.ok = movie_->ReadFrame(want, &f.bytes);
      {
        std::lock_guard<std::mutex> lk(ahead_mtx_);
        if (ahead_stop_) break;
        ahead_q_.push_back(std::move(f));
      }
      ahead_cv_.notify_all();
    }
  }

  bool TakeFrame(uint32_t idx, std::vector<uint8_t>* out) {
    if (ahead_created_) {
      std::unique_lock<std::mutex> lk(ahead_mtx_);
      while (!ahead_q_.empty() && ahead_q_.front().index < idx) {
        ahead_q_.pop_front();
        ahead_cv_.notify_all();
      }
      if (!ahead_q_.empty() && ahead_q_.front().index == idx) {
        AheadFrame f = std::move(ahead_q_.front());
        ahead_q_.pop_front();
        ahead_cv_.notify_all();
        if (f.ok) {
          *out = std::move(f.bytes);
          return true;
        }
        return false;
      }
      // Wait briefly if read-ahead thread is currently fetching idx.
      if (ahead_next_ > idx) {
        ahead_cv_.wait(lk, [&] {
          return ahead_stop_ || (!ahead_q_.empty() && ahead_q_.front().index >= idx);
        });
        if (!ahead_q_.empty() && ahead_q_.front().index == idx) {
          AheadFrame f = std::move(ahead_q_.front());
          ahead_q_.pop_front();
          ahead_cv_.notify_all();
          if (f.ok) {
            *out = std::move(f.bytes);
            return true;
          }
          return false;
        }
      }
    }
    return movie_->ReadFrame(idx, out);
  }

  std::shared_ptr<const rex::filesystem::SfdHevcMovie> movie_;
  NxvDecoder* dec_ = nullptr;
  bool have_next_ = false;
  uint32_t next_decode_ = 0;

  Thread ahead_thread_{};
  bool ahead_created_ = false;
  std::mutex ahead_mtx_;
  std::condition_variable ahead_cv_;
  std::deque<AheadFrame> ahead_q_;
  uint32_t ahead_next_ = 0;
  bool ahead_stop_ = false;
};

#else  // PC: SDK libavcodec HEVC software decoder

struct NxvPicture {
  const uint8_t* data[3] = {};
  int linesize[3] = {};
  int width = 0, height = 0;
  int nv12 = 0;
};

class MovieSession {
 public:
  explicit MovieSession(std::shared_ptr<const rex::filesystem::SfdHevcMovie> m)
      : movie_(std::move(m)) {
    const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_HEVC);
    if (codec) {
      ctx_ = avcodec_alloc_context3(codec);
      if (ctx_) {
        ctx_->width = int(movie_->width);
        ctx_->height = int(movie_->height);
        ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;
        ctx_->thread_count = 2;
        if (avcodec_open2(ctx_, codec, nullptr) < 0) {
          avcodec_free_context(&ctx_);
        }
      }
      pkt_ = av_packet_alloc();
      frame_ = av_frame_alloc();
    }
    REXLOG_INFO("[bink_hevc] opened {} (id {}, {}x{}, {} frames): PC libavcodec {}", movie_->name, movie_->id,
                movie_->width, movie_->height, movie_->frames.size(), ctx_ ? "ok" : "unavailable");
  }

  ~MovieSession() {
    if (frame_) av_frame_free(&frame_);
    if (pkt_) av_packet_free(&pkt_);
    if (ctx_) avcodec_free_context(&ctx_);
  }

  uint32_t movie_id() const { return movie_->id; }

  bool Decode(uint32_t index, NxvPicture* out) {
    if (!ctx_ || !pkt_ || !frame_ || index >= movie_->frames.size()) return false;
    if (!have_next_ || index != next_decode_) {
      uint32_t kf = index;
      while (kf > 0 && !movie_->frames[kf].keyframe) --kf;
      if (have_next_ && index > next_decode_ && kf <= next_decode_) {
        kf = next_decode_;
      } else {
        avcodec_flush_buffers(ctx_);
      }
      for (uint32_t i = kf; i < index; ++i) {
        if (!StepDecode(i, false)) return false;
      }
    }
    if (!StepDecode(index, true)) return false;
    out->data[0] = frame_->data[0];
    out->data[1] = frame_->data[1];
    out->data[2] = frame_->data[2];
    out->linesize[0] = frame_->linesize[0];
    out->linesize[1] = frame_->linesize[1];
    out->linesize[2] = frame_->linesize[2];
    out->width = frame_->width;
    out->height = frame_->height;
    out->nv12 = 0;
    have_next_ = true;
    next_decode_ = index + 1;
    return true;
  }

 private:
  bool StepDecode(uint32_t idx, bool want_pic) {
    if (!movie_->ReadFrame(idx, &buf_)) return false;
    av_packet_unref(pkt_);
    pkt_->data = buf_.data();
    pkt_->size = int(buf_.size());
    if (avcodec_send_packet(ctx_, pkt_) < 0) return false;
    if (!want_pic) {
      while (avcodec_receive_frame(ctx_, frame_) >= 0) {}
      return true;
    }
    int rc = avcodec_receive_frame(ctx_, frame_);
    if (rc == AVERROR(EAGAIN)) {
      avcodec_send_packet(ctx_, nullptr);
      rc = avcodec_receive_frame(ctx_, frame_);
    }
    return rc >= 0;
  }

  std::shared_ptr<const rex::filesystem::SfdHevcMovie> movie_;
  AVCodecContext* ctx_ = nullptr;
  AVPacket* pkt_ = nullptr;
  AVFrame* frame_ = nullptr;
  std::vector<uint8_t> buf_;
  bool have_next_ = false;
  uint32_t next_decode_ = 0;
};

#endif

struct SessionState {
  std::mutex mtx;
  std::unique_ptr<MovieSession> cur;
};

SessionState& GetSessionState() {
  static SessionState s;
  return s;
}

void CopyPlane(uint8_t* dst, uint32_t dst_pitch, const uint8_t* src, int src_pitch, uint32_t copy_w,
               uint32_t copy_h) {
  for (uint32_t y = 0; y < copy_h; ++y) {
    std::memcpy(dst + size_t(y) * dst_pitch, src + size_t(y) * src_pitch, copy_w);
  }
}

void CopyNv12Chroma(uint8_t* dst_u, uint32_t pitch_u, uint8_t* dst_v, uint32_t pitch_v, const uint8_t* src_uv,
                    int src_pitch, uint32_t cw, uint32_t ch) {
  for (uint32_t y = 0; y < ch; ++y) {
    const uint8_t* s = src_uv + size_t(y) * src_pitch;
    uint8_t* u = dst_u + size_t(y) * pitch_u;
    uint8_t* v = dst_v + size_t(y) * pitch_v;
    for (uint32_t x = 0; x < cw; ++x) {
      u[x] = s[x * 2 + 0];
      v[x] = s[x * 2 + 1];
    }
  }
}

}  // namespace

REX_EXTERN(__imp__sub_82490090);

REX_HOOK_RAW(sub_82490090) {
  if (!REXCVAR_GET(juiced2_hevc_movies)) {
    __imp__sub_82490090(ctx, base);
    return;
  }
  const uint32_t vid_start = ctx.r6.u32;
  const uint32_t vid_end = ctx.r7.u32;
  const uint32_t len = vid_end > vid_start ? (vid_end - vid_start) : 0;
  uint32_t movie_id = 0, disp_idx = 0;
  const uint8_t* vid_ptr = BinkHostPtr(base, vid_start);
  if (!vid_ptr || !FindBinkTag(vid_ptr, len, &movie_id, &disp_idx)) {
    __imp__sub_82490090(ctx, base);
    return;
  }

  auto movie = rex::filesystem::FindSfdHevcMovie(movie_id);
  if (!movie) {
    static std::atomic<uint32_t> warns{0};
    if (warns.fetch_add(1, std::memory_order_relaxed) < 8) {
      REXLOG_WARN("[bink_hevc] tag for unknown/closed movie id {} at frame {}", movie_id, disp_idx);
    }
    ctx.r3.u64 = 0;
    return;
  }

  NxvPicture pic{};
  bool decoded = false;
  {
    auto& st = GetSessionState();
    std::lock_guard<std::mutex> lk(st.mtx);
    if (!st.cur || st.cur->movie_id() != movie_id) {
      st.cur = std::make_unique<MovieSession>(movie);
    }
    decoded = st.cur->Decode(disp_idx, &pic);
  }
  if (!decoded) {
    static std::atomic<uint32_t> dec_warns{0};
    if (dec_warns.fetch_add(1, std::memory_order_relaxed) < 8) {
      REXLOG_WARN("[bink_hevc] decode failed for movie {} frame {}", movie->name, disp_idx);
    }
    ctx.r3.u64 = 0;
    return;
  }

  const uint32_t fb_va = ctx.r3.u32;
  uint8_t* fb = BinkHostPtr(base, fb_va);
  if (!fb) {
    ctx.r3.u64 = 0;
    return;
  }

  const uint32_t cur_fn = LoadBe32(fb + 20);
  uint32_t nxt_fn = cur_fn ^ 1u;
  if (LoadBe32(fb + 24 + 48u * nxt_fn + 4) != 0) {
    StoreBe32(fb + 20, nxt_fn);
  } else {
    nxt_fn = cur_fn;
  }

  const uint8_t* set = fb + 24 + 48u * nxt_fn;
  const uint32_t y_va = LoadBe32(set + 4);
  const uint32_t y_pitch = LoadBe32(set + 8);
  const uint32_t cr_va = LoadBe32(set + 16);
  const uint32_t cr_pitch = LoadBe32(set + 20);
  const uint32_t cb_va = LoadBe32(set + 28);
  const uint32_t cb_pitch = LoadBe32(set + 32);

  const uint32_t fb_y_w = LoadBe32(fb + 4);
  const uint32_t fb_y_h = LoadBe32(fb + 8);
  const uint32_t fb_c_w = LoadBe32(fb + 12);
  const uint32_t fb_c_h = LoadBe32(fb + 16);

  const uint32_t copy_w = std::min(uint32_t(pic.width), fb_y_w);
  const uint32_t copy_h = std::min(uint32_t(pic.height), fb_y_h);
  const uint32_t copy_cw = std::min((uint32_t(pic.width) + 1u) / 2u, fb_c_w);
  const uint32_t copy_ch = std::min((uint32_t(pic.height) + 1u) / 2u, fb_c_h);

  uint8_t* dst_y = BinkHostPtr(base, y_va);
  uint8_t* dst_cb = BinkHostPtr(base, cb_va);
  uint8_t* dst_cr = BinkHostPtr(base, cr_va);

  if (dst_y && y_pitch >= copy_w) {
    CopyPlane(dst_y, y_pitch, pic.data[0], pic.linesize[0], copy_w, copy_h);
    rex::memory::MarkStoreCards(y_va, y_pitch * copy_h);
  }
  if (dst_cb && dst_cr && cb_pitch >= copy_cw && cr_pitch >= copy_cw) {
    if (pic.nv12) {
      CopyNv12Chroma(dst_cb, cb_pitch, dst_cr, cr_pitch, pic.data[1], pic.linesize[1], copy_cw, copy_ch);
    } else {
      CopyPlane(dst_cb, cb_pitch, pic.data[1], pic.linesize[1], copy_cw, copy_ch);
      CopyPlane(dst_cr, cr_pitch, pic.data[2], pic.linesize[2], copy_cw, copy_ch);
    }
    rex::memory::MarkStoreCards(cb_va, cb_pitch * copy_ch);
    rex::memory::MarkStoreCards(cr_va, cr_pitch * copy_ch);
  }

  if (REXCVAR_GET(juiced2_hevc_log) && (disp_idx == 0 || disp_idx % 120 == 0)) {
    REXLOG_INFO("[bink_hevc] {} frame {}/{} -> buf {} (nv12={})", movie->name, disp_idx, movie->frames.size(),
                nxt_fn, pic.nv12);
  }
  ctx.r3.u64 = 0;
}
