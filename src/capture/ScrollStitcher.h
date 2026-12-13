#pragma once

#include <QImage>
#include <QVector>
#include <array>
#include <cstdint>

enum class StitchStatus {
    Initialized,     // First frame accepted
    Stitched,        // New content successfully stitched past previous max bottom
    NoChange,        // Frame identical to current viewport
    ScrolledUp,      // User scrolled upward into already-captured content (no growth)
    AlreadyCaptured, // User scrolled downward inside already-captured content (no growth)
    TooFast,         // No reliable overlap found (scrolled too fast or scene changed)
    MaxHeightReached // Reached maximum safe canvas height
};

struct StitchResult {
    StitchStatus status = StitchStatus::NoChange;
    int deltaY = 0;       // Newly added vertical pixels (if Stitched)
    int totalHeight = 0;  // Current total stitched height (including footer)
    double confidence = 0.0;
};

class ScrollStitcher {
public:
    ScrollStitcher();

    void reset();

    // Optional bottom exclusion (e.g. if toolbar had to overlap fullscreen selection)
    void setExcludeBottomPixels(int px) { m_excludeBottomPx = px; }

    // Feed a new captured frame from the scrolling region.
    StitchResult addFrame(const QImage &frame);

    // Get the complete stitched image (header + stitched body + latest footer).
    QImage resultImage() const;

    // Fast preview image scaled to fit targetWidth directly from canvas + footer.
    QImage previewImage(int targetWidth) const;

    bool hasImage() const { return m_usedBodyHeight > 0; }
    int totalHeight() const;
    int imageWidth() const { return m_width; }

    static constexpr int kMaxCanvasHeight = 32000;

private:
    static constexpr int kSigBins = 64;
    struct RowSignature {
        std::array<uint8_t, kSigBins> bins{};
        uint16_t variance = 0; // Horizontal texture metric
    };

    struct VerifyMetrics {
        double zncc = 0.0;      // Zero-mean normalized cross-correlation [-1..1]
        double mad = 255.0;     // 2x2-smoothed grayscale mean absolute diff [0..255]
        double stdProd = 0.0;   // sqrt(varA * varB) - measures whether overlap has real content/texture
        bool hasTexture = false;
    };

    void ensureCanvasCapacity(int requiredHeight);
    QVector<RowSignature> computeSignatures(const QImage &img, int xStart, int xEnd) const;
    int computeRowDiff(const QImage &a, int yA, const QImage &b, int yB,
                       int xStart, int xEnd, uint64_t colMask) const;
    uint64_t detectActiveColMask(const QVector<RowSignature> &prevSigs,
                                 const QVector<RowSignature> &currSigs,
                                 int yStart, int yEnd) const;
    VerifyMetrics verifyOverlapZNCC(const QImage &anchorImg, int anchorStartY,
                                    const QImage &currImg, int currStartY,
                                    int overlapH, int xStart, int xEnd,
                                    uint64_t colMask) const;

    int m_width = 0;
    int m_frameHeight = 0;
    int m_excludeBottomPx = 0;

    // Capacity-doubling canvas storing [0 .. m_usedBodyHeight)
    // Contains header [0 .. m_stickyTop) + stitched scrolling body [m_stickyTop .. m_usedBodyHeight)
    QImage m_canvas;
    int m_usedBodyHeight = 0;

    // Current viewport top Y inside m_canvas (tracks user's up/down scroll position!)
    int m_currentViewportY = 0;

    // Cached row signatures of the canvas ([0 .. m_usedBodyHeight))
    QVector<RowSignature> m_canvasSigs;

    // Last raw & accepted frames + cached signatures of last accepted frame
    QImage m_lastRawFrame;
    QImage m_lastAcceptedFrame;
    QVector<RowSignature> m_lastAcceptedSigs;

    // Sticky header / footer heights + active scrolling horizontal column mask (ignores fixed sidebars!)
    int m_stickyTop = 0;
    int m_stickyBottom = 0;
    uint64_t m_activeColMask = ~0ULL;
    bool m_stickyLocked = false;
    int m_framesStitched = 0;
};
