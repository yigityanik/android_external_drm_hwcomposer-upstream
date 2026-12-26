#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>

#include "compositor/LayerData.h"
#include "utils/fd.h"

namespace android::drm_hwcomposer {

class MdpRotator {
 public:
  static auto Create(const SharedFd &drm_fd) -> std::unique_ptr<MdpRotator>;

  ~MdpRotator();
  MdpRotator(const MdpRotator &) = delete;
  auto operator=(const MdpRotator &) = delete;

  static bool CanRotate(const LayerData &layer);

  auto Rotate(const LayerData &layer, uint64_t gen) -> std::optional<LayerData>;

  void KeepReserved();

 private:
  struct Target;

  explicit MdpRotator(SharedFd drm_fd) : fd_(std::move(drm_fd)) {
  }

  auto GetTarget(uint32_t width, uint32_t height, uint32_t format)
      -> std::shared_ptr<Target>;

  SharedFd fd_;
  static constexpr int kRing = 3;
  std::array<std::shared_ptr<Target>, kRing> ring_{};
  int next_ = 0;

  struct Key {
    const void *fb;
    uint64_t gen;
    LayerTransform transform;
    std::optional<FRect> crop;
  };
  std::optional<Key> last_key_;
  std::optional<LayerData> last_out_;
  uint32_t fails_ = 0;
  uint32_t busy_streak_ = 0;
  static constexpr uint32_t kMaxStale = 3;
  uint32_t stale_ = 0;
  uint32_t logged_ = 0;
  int64_t retry_after_ns_ = 0;
};

}
