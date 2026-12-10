#ifndef PEREGRINE_TEST_INTEGRATION_ERROR_INJECT_FRAME_UTIL_H_
#define PEREGRINE_TEST_INTEGRATION_ERROR_INJECT_FRAME_UTIL_H_

#include <sys/socket.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>

namespace peregrine::integration {

// Size of every serialized Peregrine wire header.
inline constexpr size_t kFrameHeaderSize = 64;

// How an injected disconnect ends the TCP connection.
enum class DisconnectMode {
  kEof,  // Graceful close (FIN)
  kRst,  // Abrupt reset (RST)
};

// Where within a frame the connection is cut.
enum class DisconnectPoint {
  kMidHeader,    // After half of the header
  kAfterHeader,  // After the full header, before any payload
  kMidPayload,   // After the full header and half of the payload
};

// Returns the payload length if the `kFrameHeaderSize` bytes at `header` are
// the header of a data chunk, or nullopt otherwise (acks included).
// Mirrors the header prefix in src/internal/chunk/header.fbs.
inline std::optional<uint32_t> ParseDataChunkHeader(const void* header) {
  constexpr uint16_t kMagic = 0x4750;
  constexpr uint8_t kOpcodeData = 2;
  constexpr uint8_t kOpcodeReadData = 4;

  const auto* const bytes = static_cast<const uint8_t*>(header);
  uint16_t magic = 0;
  uint32_t payload_len = 0;
  std::memcpy(&magic, bytes, sizeof(magic));
  std::memcpy(&payload_len, bytes + 8, sizeof(payload_len));
  const uint8_t opcode = bytes[3];
  if (magic != kMagic || payload_len == 0 ||
      (opcode != kOpcodeData && opcode != kOpcodeReadData)) {
    return std::nullopt;
  }
  return payload_len;
}

// Breaks the TCP connection on `fd`.
inline void BreakConnection(int fd, DisconnectMode mode) {
  if (mode == DisconnectMode::kRst) {
    struct sockaddr unspec = {};
    unspec.sa_family = AF_UNSPEC;
    ::connect(fd, &unspec, sizeof(unspec));
  } else {
    ::shutdown(fd, SHUT_RDWR);
  }
}

}  // namespace peregrine::integration

#endif  // PEREGRINE_TEST_INTEGRATION_ERROR_INJECT_FRAME_UTIL_H_
