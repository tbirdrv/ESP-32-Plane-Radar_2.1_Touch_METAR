#pragma once

#include <cstddef>
#include <cstdint>

namespace services::nearby_airports {

enum Category : uint8_t {
  kPrivate = 1,
  kHeliport = 2,
  kSeaplane = 4,
  kTurfOnly = 8,
  kUnknownAccess = 16,
  kUnknownSurface = 32,
  kUnsupported = 64,
};

struct Feature {
  uint8_t id[16];
  uint8_t airport_id[16];
  int32_t lat_a;
  int32_t lon_a;
  int32_t lat_b;
  int32_t lon_b;
  char ident[5];
  bool runway;
  uint8_t category;
  uint8_t surface;
  uint16_t airport_index;
  bool pending;
  bool has_geometry;
};

enum class Status : uint8_t {
  kDisabled,
  kPending,
  kReady,
  kError,
};

struct Snapshot {
  Status status;
  size_t airports;
  size_t runways;
  char error[64];
};

using Visitor = void (*)(const Feature&, void*);

void init();
void tick();
Snapshot status();
void visit(Visitor visitor, void* context);

}  // namespace services::nearby_airports
