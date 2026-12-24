#pragma once

#include <cstdint>

class GfxRenderer;

// Release caches which are rebuilt lazily before an HTTPS handshake. This
// improves the largest contiguous heap block without changing font selection
// or EPUB cache contents.
void reclaimHeapForTls(GfxRenderer& renderer, const char* tag);

// Lends the display framebuffer's existing allocation (without freeing it) to
// mbedTLS for large (>= 4 KB) I/O buffers during a blocking HTTPS request.
// Because the framebuffer allocation itself is never freed, lwIP/Wi-Fi cannot
// fragment or steal it and restoration can never fail.
// Callers must hold RenderLock for the full lifetime of this object.
class TlsFrameBufferLoan {
 public:
  TlsFrameBufferLoan(GfxRenderer& renderer, const char* tag);
  ~TlsFrameBufferLoan() { end(); }
  void end();
  bool active() const { return active_; }
  uint32_t poolHits() const { return poolHits_; }

  TlsFrameBufferLoan(const TlsFrameBufferLoan&) = delete;
  TlsFrameBufferLoan& operator=(const TlsFrameBufferLoan&) = delete;

 private:
  GfxRenderer& renderer_;
  const char* tag_;
  bool active_ = false;
  uint32_t poolHits_ = 0;
};
