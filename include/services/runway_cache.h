#pragma once

#include <cstddef>
#include <cstdint>

#include <LovyanGFX.hpp>

namespace services::runway_cache {

enum class Status : uint8_t {
  kNotFetched,
  kPending,
  kReady,
  kNoData,
  kError,
};

void init();
void invalidateSlot(uint8_t slot);
void requestSlot(uint8_t slot, bool priority = false, bool force = false);
Status status(uint8_t slot);
/** Human-readable reason for the most recent kError/kNoData result for a slot, or "" if none. */
const char* lastErrorDetail(uint8_t slot);
void drawActive(lgfx::LGFXBase& gfx);

}  // namespace services::runway_cache
