#define ATRACE_TAG ATRACE_TAG_GRAPHICS

#include "MdpRotator.h"

#include <drm/drm_fourcc.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>

#include <sync/sync.h>
#include <utils/Timers.h>
#include <utils/Trace.h>

#include "drm/DrmFbImporter.h"
#include "utils/log.h"

namespace android::drm_hwcomposer {

namespace {

struct drm_msm_mdp_rotate {
  uint32_t src_handle;
  uint32_t format;
  uint32_t src_width, src_height;
  uint32_t src_pitch[2];
  uint32_t src_offset[2];
  uint32_t crop_x, crop_y, crop_w, crop_h;
  uint32_t dst_handle;
  uint32_t dst_pitch[2];
  uint32_t dst_offset[2];
  uint32_t rotation;
  uint32_t flags;
};
constexpr uint32_t kMsmMdpRotate = 0x30;
constexpr uint32_t kReserveOnly = 0x1;
#define DRM_IOCTL_MSM_MDP_ROTATE \
  DRM_IOW(DRM_COMMAND_BASE + kMsmMdpRotate, struct drm_msm_mdp_rotate)

int RotIoctl(int fd, unsigned long req, void *arg) {
  int ret = 0;
  do {
    ret = ioctl(fd, req, arg);
  } while (ret == -1 && errno == EINTR);
  return ret;
}

constexpr int kAcquireTimeoutMs = 30;

bool IsYuv420(uint32_t format) {
  return format == DRM_FORMAT_NV12 || format == DRM_FORMAT_NV21;
}

int Bpp(uint32_t format) {
  switch (format) {
    case DRM_FORMAT_NV12:
    case DRM_FORMAT_NV21:
      return 1;
    case DRM_FORMAT_RGB565:
    case DRM_FORMAT_BGR565:
      return 2;
    case DRM_FORMAT_RGB888:
    case DRM_FORMAT_BGR888:
      return 3;
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_ARGB8888:
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_ABGR8888:
    case DRM_FORMAT_RGBX8888:
    case DRM_FORMAT_RGBA8888:
    case DRM_FORMAT_BGRX8888:
    case DRM_FORMAT_BGRA8888:
      return 4;
    default:
      return 0;
  }
}

}

struct MdpRotator::Target : public IDrmFbIdHandle, public PrimeFdsSharedBase {
  SharedFd fd;
  uint32_t width = 0, height = 0, format = 0;
  uint32_t handle = 0;
  uint32_t fb_id = 0;
  int prime_fd = -1;
  uint32_t pitch[2]{};
  uint32_t offset[2]{};

  auto GetFbId() const -> uint32_t override {
    return fb_id;
  }

  ~Target() override {
    if (fb_id != 0)
      drmModeRmFB(*fd, fb_id);
    if (prime_fd >= 0)
      close(prime_fd);
    if (handle != 0) {
      struct drm_gem_close gc = {.handle = handle, .pad = 0};
      drmIoctl(*fd, DRM_IOCTL_GEM_CLOSE, &gc);
    }
  }
};

auto MdpRotator::Create(const SharedFd &drm_fd)
    -> std::unique_ptr<MdpRotator> {
  if (!drm_fd)
    return {};
  drmVersionPtr ver = drmGetVersion(*drm_fd);
  if (ver == nullptr)
    return {};
  const bool is_msm = strcmp(ver->name, "msm") == 0;
  drmFreeVersion(ver);
  if (!is_msm)
    return {};

  struct drm_msm_mdp_rotate a {};
  a.flags = kReserveOnly;
  if (RotIoctl(*drm_fd, DRM_IOCTL_MSM_MDP_ROTATE, &a) != 0 &&
      errno != EBUSY && errno != EAGAIN) {
    ALOGI("MDP rotator not available (errno %d)", errno);
    return {};
  }
  ALOGI("MDP rotator available");
  return std::unique_ptr<MdpRotator>(new MdpRotator(drm_fd));
}

MdpRotator::~MdpRotator() = default;

bool MdpRotator::CanRotate(const LayerData &layer) {
  if (!layer.bi || !layer.fb || !layer.pi.transform.rotate90)
    return false;
  const auto &bi = *layer.bi;
  if (Bpp(bi.format) == 0)
    return false;
  if (bi.modifiers[0] != DRM_FORMAT_MOD_LINEAR &&
      bi.modifiers[0] != DRM_FORMAT_MOD_INVALID)
    return false;
  if (bi.prime_fds[0] < 0)
    return false;
  if (IsYuv420(bi.format) && bi.prime_fds[1] >= 0 &&
      bi.prime_fds[1] != bi.prime_fds[0])
    return false;
  return bi.width <= 2048 && bi.height <= 2048;
}

auto MdpRotator::GetTarget(uint32_t width, uint32_t height, uint32_t format)
    -> std::shared_ptr<Target> {
  if (last_out_ && ring_[next_] && last_out_->fb == ring_[next_])
    next_ = (next_ + 1) % kRing;
  auto &slot = ring_[next_];
  next_ = (next_ + 1) % kRing;
  if (slot && slot->width == width && slot->height == height &&
      slot->format == format)
    return slot;
  slot.reset();

  auto t = std::make_shared<Target>();
  t->fd = fd_;
  t->width = width;
  t->height = height;
  t->format = format;

  const bool yuv = IsYuv420(format);
  struct drm_mode_create_dumb create {};
  create.width = width;
  create.height = yuv ? height * 3 / 2 : height;
  create.bpp = Bpp(format) * 8;
  if (drmIoctl(*fd_, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0) {
    ALOGE("rotator: CREATE_DUMB %ux%u failed: %d", width, height, errno);
    return {};
  }
  t->handle = create.handle;
  t->pitch[0] = create.pitch;
  if (yuv) {
    t->pitch[1] = create.pitch;
    t->offset[1] = create.pitch * height;
  }

  uint32_t handles[4] = {t->handle, yuv ? t->handle : 0, 0, 0};
  uint32_t pitches[4] = {t->pitch[0], t->pitch[1], 0, 0};
  uint32_t offsets[4] = {0, t->offset[1], 0, 0};
  if (drmModeAddFB2(*fd_, width, height, format, handles, pitches, offsets,
                    &t->fb_id, 0) != 0) {
    ALOGE("rotator: AddFB2 %ux%u %c%c%c%c failed: %d", width, height,
          format & 0xff, (format >> 8) & 0xff, (format >> 16) & 0xff,
          format >> 24, errno);
    return {};
  }
  if (drmPrimeHandleToFD(*fd_, t->handle, DRM_CLOEXEC, &t->prime_fd) != 0)
    t->prime_fd = -1;

  slot = t;
  return t;
}

void MdpRotator::KeepReserved() {
  struct drm_msm_mdp_rotate a {};
  a.flags = kReserveOnly;
  RotIoctl(*fd_, DRM_IOCTL_MSM_MDP_ROTATE, &a);
}

auto MdpRotator::Rotate(const LayerData &layer, uint64_t gen)
    -> std::optional<LayerData> {
  if (!CanRotate(layer))
    return {};
  const int64_t now = systemTime(SYSTEM_TIME_MONOTONIC);
  if (now < retry_after_ns_)
    return {};
  const auto &bi = *layer.bi;
  const auto &tr = layer.pi.transform;

  Key key{.fb = layer.fb.get(),
          .gen = gen,
          .transform = tr,
          .crop = layer.pi.source_crop.f_rect};
  auto reuse_last = [&]() {
    LayerData out = *last_out_;
    out.pi.display_frame = layer.pi.display_frame;
    out.pi.alpha = layer.pi.alpha;
    out.colorspace = layer.colorspace;
    out.transfer_func = layer.transfer_func;
    out.brightness = layer.brightness;
    return out;
  };
  const bool same_geom = last_key_ && last_out_ &&
                         last_key_->crop == key.crop &&
                         last_key_->transform.hflip == tr.hflip &&
                         last_key_->transform.vflip == tr.vflip &&
                         last_out_->bi->format == bi.format;
  auto transient = [&](const char *why, int err) -> std::optional<LayerData> {
    if (stale_++ < kMaxStale && same_geom) {
      if (logged_++ < 20)
        ALOGW("rotator: %s (%d), repeating last frame", why, err);
      return reuse_last();
    }
    if (logged_++ < 20)
      ALOGW("rotator: %s (%d), GPU fallback", why, err);
    return {};
  };
  if (same_geom && last_key_->fb == key.fb && last_key_->gen == key.gen) {
    KeepReserved();
    return reuse_last();
  }

  FRect fc = layer.pi.source_crop.f_rect.value_or(
      FRect{0, 0, float(bi.width), float(bi.height)});
  auto x0 = uint32_t(std::max(0.F, std::floor(fc.left)));
  auto y0 = uint32_t(std::max(0.F, std::floor(fc.top)));
  auto x1 = std::min(bi.width, uint32_t(std::ceil(fc.right)));
  auto y1 = std::min(bi.height, uint32_t(std::ceil(fc.bottom)));
  if (IsYuv420(bi.format)) {
    x0 &= ~1U;
    y0 &= ~1U;
    x1 = std::min(bi.width & ~1U, (x1 + 1) & ~1U);
    y1 = std::min(bi.height & ~1U, (y1 + 1) & ~1U);
  }
  if (x1 <= x0 || y1 <= y0)
    return {};
  const uint32_t cw = x1 - x0;
  const uint32_t ch = y1 - y0;
  const uint32_t ow = ch;
  const uint32_t oh = cw;

  auto target = GetTarget(ow, oh, bi.format);
  if (!target)
    return {};

  if (layer.acquire_fence && *layer.acquire_fence >= 0) {
    ATRACE_NAME("rotator: wait acquire");
    if (sync_wait(*layer.acquire_fence, kAcquireTimeoutMs) != 0)
      return transient("acquire fence timeout", errno);
  }

  uint32_t src_handle = 0;
  if (drmPrimeFDToHandle(*fd_, bi.prime_fds[0], &src_handle) != 0)
    return {};

  struct drm_msm_mdp_rotate a {};
  a.src_handle = src_handle;
  a.format = bi.format;
  a.src_width = bi.width;
  a.src_height = bi.height;
  a.src_pitch[0] = bi.pitches[0];
  a.src_offset[0] = bi.offsets[0];
  if (IsYuv420(bi.format)) {
    a.src_pitch[1] = bi.pitches[1];
    a.src_offset[1] = bi.offsets[1];
  }
  a.crop_x = x0;
  a.crop_y = y0;
  a.crop_w = cw;
  a.crop_h = ch;
  a.dst_handle = target->handle;
  a.dst_pitch[0] = target->pitch[0];
  a.dst_pitch[1] = target->pitch[1];
  a.dst_offset[0] = target->offset[0];
  a.dst_offset[1] = target->offset[1];
  a.rotation = DRM_MODE_ROTATE_270;
  if (tr.hflip)
    a.rotation |= DRM_MODE_REFLECT_X;
  if (tr.vflip)
    a.rotation |= DRM_MODE_REFLECT_Y;

  {
    ATRACE_NAME("rotator: rotate");
    if (RotIoctl(*fd_, DRM_IOCTL_MSM_MDP_ROTATE, &a) != 0) {
      const int err = errno;
      if (err != EBUSY && err != EAGAIN && fails_++ < 10)
        ALOGE("rotator: rotate %ux%u fmt %08x failed: %d", cw, ch, bi.format,
              err);
      if (++busy_streak_ >= 60 || (err != EBUSY && err != EAGAIN)) {
        ALOGW("rotator: unavailable (%d), GPU fallback for 5 s", err);
        busy_streak_ = 0;
        retry_after_ns_ = now + 5'000'000'000LL;
      }
      return transient("rotate ioctl", err);
    }
  }

  busy_streak_ = 0;
  stale_ = 0;

  auto map = [&](float x, float y, float &ox, float &oy) {
    float u = x - float(x0);
    float v = y - float(y0);
    if (tr.hflip)
      u = float(cw) - u;
    if (tr.vflip)
      v = float(ch) - v;
    ox = float(ch) - v;
    oy = u;
  };
  float ax = 0, ay = 0, bx = 0, by = 0;
  map(fc.left, fc.top, ax, ay);
  map(fc.right, fc.bottom, bx, by);

  LayerData out{};
  BufferInfo obi = bi;
  obi.width = ow;
  obi.height = oh;
  obi.pitches[0] = target->pitch[0];
  obi.pitches[1] = target->pitch[1];
  obi.offsets[0] = target->offset[0];
  obi.offsets[1] = target->offset[1];
  obi.prime_fds[0] = target->prime_fd;
  obi.prime_fds[1] = IsYuv420(bi.format) ? target->prime_fd : -1;
  obi.prime_fds[2] = obi.prime_fds[3] = -1;
  obi.modifiers[0] = obi.modifiers[1] = DRM_FORMAT_MOD_LINEAR;
  obi.fds_shared = target;
  out.bi = obi;
  out.fb = target;
  out.pi.transform = {};
  out.pi.alpha = layer.pi.alpha;
  out.pi.source_crop.f_rect = FRect{std::min(ax, bx), std::min(ay, by),
                                    std::max(ax, bx), std::max(ay, by)};
  out.pi.display_frame = layer.pi.display_frame;
  out.colorspace = layer.colorspace;
  out.transfer_func = layer.transfer_func;
  out.brightness = layer.brightness;

  last_key_ = key;
  last_out_ = out;
  return out;
}

}
