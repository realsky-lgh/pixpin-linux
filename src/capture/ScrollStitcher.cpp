#include "ScrollStitcher.h"
#include <QDebug>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <set>

ScrollStitcher::ScrollStitcher() {
    reset();
}

void ScrollStitcher::reset() {
    m_width = 0;
    m_frameHeight = 0;
    m_canvas = QImage();
    m_usedBodyHeight = 0;
    m_currentViewportY = 0;
    m_canvasSigs.clear();
    m_lastRawFrame = QImage();
    m_lastAcceptedFrame = QImage();
    m_lastAcceptedSigs.clear();
    m_stickyTop = 0;
    m_stickyBottom = 0;
    m_activeColMask = ~0ULL;
    m_stickyLocked = false;
    m_framesStitched = 0;
}

int ScrollStitcher::totalHeight() const {
    if (m_usedBodyHeight <= 0) return 0;
    return m_usedBodyHeight + m_stickyBottom;
}

void ScrollStitcher::ensureCanvasCapacity(int requiredHeight) {
    if (!m_canvas.isNull() && m_canvas.height() >= requiredHeight) {
        return;
    }

    int newCap = m_canvas.isNull() ? std::max(2048, requiredHeight * 2) : m_canvas.height();
    while (newCap < requiredHeight) {
        newCap *= 2;
    }
    newCap = std::min(newCap, kMaxCanvasHeight + 64);

    QImage newCanvas(m_width, newCap, QImage::Format_RGB32);
    if (!m_canvas.isNull() && m_usedBodyHeight > 0) {
        const int bytesPerRow = m_width * 4;
        for (int y = 0; y < m_usedBodyHeight; ++y) {
            std::memcpy(newCanvas.scanLine(y), m_canvas.constScanLine(y), bytesPerRow);
        }
    }
    m_canvas = std::move(newCanvas);
}

QVector<ScrollStitcher::RowSignature> ScrollStitcher::computeSignatures(
    const QImage &img, int xStart, int xEnd) const {
    const int h = img.height();
    const int spanW = std::max(1, xEnd - xStart);
    QVector<RowSignature> sigs(h);

    for (int y = 0; y < h; ++y) {
        const uchar *row = img.constScanLine(y);
        RowSignature &sig = sigs[y];
        int prevGray = -1;
        int totalGrad = 0;

        for (int b = 0; b < kSigBins; ++b) {
            int bx0 = xStart + (b * spanW) / kSigBins;
            int bx1 = xStart + ((b + 1) * spanW) / kSigBins;
            if (bx1 <= bx0) bx1 = std::min(xEnd, bx0 + 1);

            int step = std::max(1, (bx1 - bx0) / 6);
            int sum = 0;
            int cnt = 0;
            int binMin = 255;
            int binMax = 0;

            for (int x = bx0; x < bx1; x += step) {
                const uchar *px = row + x * 4;
                int gray = (px[2] * 77 + px[1] * 150 + px[0] * 29) >> 8;
                sum += gray;
                ++cnt;
                if (gray < binMin) binMin = gray;
                if (gray > binMax) binMax = gray;
            }
            int avg = cnt > 0 ? (sum / cnt) : 0;
            sig.bins[b] = static_cast<uint8_t>(avg);

            totalGrad += (binMax - binMin);
            if (prevGray >= 0) {
                totalGrad += std::abs(avg - prevGray);
            }
            prevGray = avg;
        }
        sig.variance = static_cast<uint16_t>(std::min(65535, totalGrad / kSigBins));
    }
    return sigs;
}

uint64_t ScrollStitcher::detectActiveColMask(
    const QVector<RowSignature> &prevSigs,
    const QVector<RowSignature> &currSigs,
    int yStart, int yEnd) const {
    if (prevSigs.size() != currSigs.size() || yEnd <= yStart) {
        return ~0ULL;
    }

    int yStep = std::max(1, (yEnd - yStart) / 80);
    int minActive = kSigBins;
    int maxActive = -1;
    int activeCount = 0;

    for (int b = 0; b < kSigBins; ++b) {
        int diffSum = 0;
        int maxDiff = 0;
        int cnt = 0;
        for (int y = yStart; y < yEnd; y += yStep) {
            int d = std::abs(int(prevSigs[y].bins[b]) - int(currSigs[y].bins[b]));
            diffSum += d;
            if (d > maxDiff) maxDiff = d;
            ++cnt;
        }
        double meanDiff = cnt > 0 ? double(diffSum) / double(cnt) : 0.0;
        if (meanDiff >= 1.2 || maxDiff >= 10) {
            if (b < minActive) minActive = b;
            if (b > maxActive) maxActive = b;
            ++activeCount;
        }
    }

    // Only narrow column mask if a meaningful scrolling pane (>= 6 bins) changed
    // and excluded sidebars exist on left or right
    if (activeCount < 6 || minActive > maxActive) {
        return ~0ULL;
    }

    // Use contiguous span [minActive .. maxActive] so internal blank columns stay included
    // while fixed left/right sidebars outside the span are excluded!
    uint64_t mask = 0;
    for (int b = minActive; b <= maxActive; ++b) {
        mask |= (1ULL << b);
    }
    return mask;
}

int ScrollStitcher::computeRowDiff(
    const QImage &a, int yA, const QImage &b, int yB,
    int xStart, int xEnd, uint64_t colMask) const {
    const uchar *rowA = a.constScanLine(yA);
    const uchar *rowB = b.constScanLine(yB);
    const int spanW = std::max(1, xEnd - xStart);
    const int step = std::max(1, spanW / 96);

    int totalDiff = 0;
    int count = 0;
    for (int x = xStart; x < xEnd; x += step) {
        int bin = ((x - xStart) * kSigBins) / spanW;
        if (bin >= kSigBins) bin = kSigBins - 1;
        if (!((colMask >> bin) & 1ULL)) continue;

        const uchar *pa = rowA + x * 4;
        const uchar *pb = rowB + x * 4;
        totalDiff += std::abs(int(pa[0]) - int(pb[0]))
                   + std::abs(int(pa[1]) - int(pb[1]))
                   + std::abs(int(pa[2]) - int(pb[2]));
        ++count;
    }
    return count > 0 ? (totalDiff / (count * 3)) : 0;
}

ScrollStitcher::VerifyMetrics ScrollStitcher::verifyOverlapZNCC(
    const QImage &anchorImg, int anchorStartY,
    const QImage &currImg, int currStartY,
    int overlapH, int xStart, int xEnd,
    uint64_t colMask) const {
    VerifyMetrics m;
    if (overlapH <= 1) return m;

    const int spanW = std::max(1, xEnd - xStart);
    const int maxX = std::min(xEnd, anchorImg.width() - 1);
    const int maxYA = anchorImg.height() - 1;
    const int maxYC = currImg.height() - 1;

    // Collect active horizontal sample positions (~128 samples across active bins)
    int activeSpanBins = 0;
    for (int b = 0; b < kSigBins; ++b) {
        if ((colMask >> b) & 1ULL) ++activeSpanBins;
    }
    if (activeSpanBins == 0) {
        colMask = ~0ULL;
        activeSpanBins = kSigBins;
    }

    const int effectiveW = std::max(1, (spanW * activeSpanBins) / kSigBins);
    const int xStep = std::max(2, effectiveW / 120);
    const int yStep = std::max(1, overlapH / 100);

    double sumA = 0.0, sumB = 0.0;
    double sumA2 = 0.0, sumB2 = 0.0;
    double sumAB = 0.0;
    double sumAbsDiff = 0.0;
    long long N = 0;

    auto grayAt = [](const uchar *px) -> int {
        return (px[2] * 77 + px[1] * 150 + px[0] * 29) >> 8;
    };

    for (int i = 0; i < overlapH - 1; i += yStep) {
        int ya = anchorStartY + i;
        int yc = currStartY + i;
        if (ya >= maxYA || yc >= maxYC) break;

        const uchar *rA0 = anchorImg.constScanLine(ya);
        const uchar *rA1 = anchorImg.constScanLine(ya + 1);
        const uchar *rC0 = currImg.constScanLine(yc);
        const uchar *rC1 = currImg.constScanLine(yc + 1);

        for (int x = xStart; x < maxX; x += xStep) {
            int bin = ((x - xStart) * kSigBins) / spanW;
            if (bin >= kSigBins) bin = kSigBins - 1;
            if (!((colMask >> bin) & 1ULL)) continue;

            // 2x2 box-averaged grayscale absorbs 0.5px fractional-scaling subpixel font antialiasing!
            double a = 0.25 * (grayAt(rA0 + x * 4) + grayAt(rA0 + (x + 1) * 4)
                             + grayAt(rA1 + x * 4) + grayAt(rA1 + (x + 1) * 4));
            double b = 0.25 * (grayAt(rC0 + x * 4) + grayAt(rC0 + (x + 1) * 4)
                             + grayAt(rC1 + x * 4) + grayAt(rC1 + (x + 1) * 4));

            sumA += a;
            sumB += b;
            sumA2 += a * a;
            sumB2 += b * b;
            sumAB += a * b;
            sumAbsDiff += std::abs(a - b);
            ++N;
        }
    }

    if (N < 32) return m;

    double invN = 1.0 / double(N);
    double meanA = sumA * invN;
    double meanB = sumB * invN;
    double varA = std::max(0.0, sumA2 * invN - meanA * meanA);
    double varB = std::max(0.0, sumB2 * invN - meanB * meanB);
    double covAB = sumAB * invN - meanA * meanB;

    m.mad = sumAbsDiff * invN;
    m.stdProd = std::sqrt(varA * varB);
    m.hasTexture = (varA > 16.0 && varB > 16.0);

    if (m.stdProd > 4.0) {
        m.zncc = std::clamp(covAB / m.stdProd, -1.0, 1.0);
    } else {
        // Both regions are nearly uniform solid color
        m.zncc = (m.mad <= 1.8) ? 1.0 : 0.0;
    }
    return m;
}

StitchResult ScrollStitcher::addFrame(const QImage &rawFrame) {
    StitchResult res;
    if (rawFrame.isNull() || rawFrame.width() < 16 || rawFrame.height() < 32) {
        res.status = StitchStatus::NoChange;
        res.totalHeight = totalHeight();
        return res;
    }

    QImage curr = rawFrame;
    if (m_excludeBottomPx > 0 && curr.height() > m_excludeBottomPx + 48) {
        curr = curr.copy(0, 0, curr.width(), curr.height() - m_excludeBottomPx);
    }
    if (curr.format() != QImage::Format_RGB32) {
        curr = curr.convertToFormat(QImage::Format_RGB32);
    }

    const int w = curr.width();
    const int h = curr.height();

    // Horizontal matching span excluding potential thin right scrollbar
    int xStart = (w > 120) ? 4 : 0;
    int xEnd = (w > 120) ? (w - std::clamp(w / 16, 18, 36)) : w;
    if (xEnd <= xStart + 16) {
        xStart = 0;
        xEnd = w;
    }

    // First frame initializes canvas
    if (m_usedBodyHeight == 0) {
        m_width = w;
        m_frameHeight = h;
        ensureCanvasCapacity(h);

        const int bytesPerRow = w * 4;
        for (int y = 0; y < h; ++y) {
            std::memcpy(m_canvas.scanLine(y), curr.constScanLine(y), bytesPerRow);
        }
        m_usedBodyHeight = h;
        m_currentViewportY = 0;
        m_canvasSigs = computeSignatures(curr, xStart, xEnd);
        m_lastRawFrame = curr;
        m_lastAcceptedFrame = curr;
        m_lastAcceptedSigs = m_canvasSigs;

        res.status = StitchStatus::Initialized;
        res.deltaY = 0;
        res.totalHeight = totalHeight();
        res.confidence = 1.0;
        return res;
    }

    if (w != m_width || h != m_frameHeight) {
        res.status = StitchStatus::NoChange;
        res.totalHeight = totalHeight();
        return res;
    }

    // Quick identical frame rejection against last raw frame
    {
        VerifyMetrics vmLast = verifyOverlapZNCC(m_lastRawFrame, 0, curr, 0, h, xStart, xEnd, ~0ULL);
        if (vmLast.mad < 0.5 && vmLast.zncc > 0.996) {
            res.status = StitchStatus::NoChange;
            res.totalHeight = totalHeight();
            return res;
        }
        m_lastRawFrame = curr;
    }

    // Compute 64-bin row signatures for current frame
    QVector<RowSignature> currSigs = computeSignatures(curr, xStart, xEnd);

    // Detect active scrolling columns (automatically excludes fixed left/right sidebars!)
    uint64_t colMask = m_activeColMask;
    int activeTop = m_stickyTop;
    int activeBottom = h - m_stickyBottom;
    int candTop = m_stickyTop;
    int candBottom = m_stickyBottom;
    uint64_t candColMask = m_activeColMask;

    if (!m_stickyLocked) {
        candColMask = detectActiveColMask(m_lastAcceptedSigs, currSigs, 0, h);
        colMask = candColMask;

        int firstChanged = 0;
        while (firstChanged < h && computeRowDiff(m_lastAcceptedFrame, firstChanged, curr, firstChanged, xStart, xEnd, colMask) <= 2) {
            ++firstChanged;
        }

        int lastChanged = h - 1;
        while (lastChanged > firstChanged && computeRowDiff(m_lastAcceptedFrame, lastChanged, curr, lastChanged, xStart, xEnd, colMask) <= 2) {
            --lastChanged;
        }

        int spanRows = std::max(1, lastChanged - firstChanged + 1);
        int changedRows = 0;
        for (int y = firstChanged; y <= lastChanged; ++y) {
            if (computeRowDiff(m_lastAcceptedFrame, y, curr, y, xStart, xEnd, colMask) > 2) {
                ++changedRows;
            }
        }

        // Require broad vertical change (actual scroll, not a blinking cursor)
        if (spanRows >= std::max(80, h / 3) && changedRows >= spanRows / 3) {
            int topStatic = firstChanged;
            int bottomStatic = (h - 1) - lastChanged;
            int maxSticky = h * 3 / 10;

            int detectedTop = 0;
            if (topStatic >= 8 && topStatic <= maxSticky) {
                int texturedTop = 0;
                for (int y = 0; y < topStatic; ++y) {
                    if (currSigs[y].variance >= 8) ++texturedTop;
                }
                if (texturedTop >= 3) {
                    detectedTop = topStatic;
                }
            }

            int detectedBottom = 0;
            if (bottomStatic >= 8 && bottomStatic <= maxSticky) {
                int texturedBottom = 0;
                for (int y = h - bottomStatic; y < h; ++y) {
                    if (currSigs[y].variance >= 8) ++texturedBottom;
                }
                if (texturedBottom >= 3) {
                    detectedBottom = bottomStatic;
                }
            }

            if (h - detectedTop - detectedBottom >= std::max(80, h / 3)) {
                candTop = detectedTop;
                candBottom = detectedBottom;
                activeTop = candTop;
                activeBottom = h - candBottom;
            }
        } else {
            // Tiny localized change (e.g. blinking cursor): keep full columns so NoChange triggers cleanly
            candColMask = ~0ULL;
            colMask = ~0ULL;
        }
    }

    const int activeH = activeBottom - activeTop;
    const int anchorEnd = m_stickyLocked ? m_usedBodyHeight : (m_frameHeight - candBottom);

    if (activeH < 48 || anchorEnd < activeTop + activeH) {
        res.status = StitchStatus::TooFast;
        res.totalHeight = totalHeight();
        return res;
    }

    const int minOverlap = std::max(28, std::min(80, activeH / 6));
    const int minCandY = activeTop;
    const int maxExistingY = anchorEnd - activeH;
    const int maxExtendY = anchorEnd - minOverlap;

    // Pre-extract active bin indices for ultra-fast coarse loop
    int activeBins[kSigBins];
    int numActiveBins = 0;
    for (int b = 0; b < kSigBins; ++b) {
        if ((colMask >> b) & 1ULL) {
            activeBins[numActiveBins++] = b;
        }
    }
    if (numActiveBins == 0) {
        for (int b = 0; b < kSigBins; ++b) activeBins[numActiveBins++] = b;
    }

    // Helper: coarse 64-bin weighted SAD over ONLY active scrolling columns
    auto evalCoarse = [&](int candY) -> double {
        int overlapH = std::min(activeH, anchorEnd - candY);
        if (overlapH < minOverlap) return 255.0;
        int rowStep = std::max(1, overlapH / 96);
        long long diffSum = 0;
        long long weightSum = 0;
        for (int i = 0; i < overlapH; i += rowStep) {
            const RowSignature &sa = m_canvasSigs[candY + i];
            const RowSignature &sc = currSigs[activeTop + i];
            int weight = (sa.variance >= 6 || sc.variance >= 6) ? 4 : 1;
            int rowDiff = 0;
            for (int k = 0; k < numActiveBins; ++k) {
                int b = activeBins[k];
                rowDiff += std::abs(int(sa.bins[b]) - int(sc.bins[b]));
            }
            diffSum += static_cast<long long>(rowDiff) * weight;
            weightSum += static_cast<long long>(numActiveBins) * weight;
        }
        return weightSum > 0 ? (double(diffSum) / double(weightSum)) : 255.0;
    };

    // Stage 1: Unified Bidirectional Coarse Search (Existing canvas + Downward extension)
    struct Candidate {
        int candY;
        double score;
    };
    QVector<Candidate> coarseCands;

    int localStart1 = std::max(minCandY, m_currentViewportY - activeH);
    int localEnd1 = std::min(maxExtendY, m_currentViewportY + (activeH - minOverlap));
    int localStart2 = std::max(minCandY, maxExistingY - activeH);
    int localEnd2 = maxExtendY;

    for (int y = minCandY; y < std::min(localStart1, localStart2); y += 4) {
        coarseCands.push_back({y, evalCoarse(y)});
    }
    for (int y = localStart1; y <= localEnd1; y += 2) {
        coarseCands.push_back({y, evalCoarse(y)});
    }
    int w2Start = std::max(localStart2, localEnd1 + 1);
    for (int y = w2Start; y <= localEnd2; y += 2) {
        coarseCands.push_back({y, evalCoarse(y)});
    }
    int clampedCurrY = std::clamp(m_currentViewportY, minCandY, maxExistingY);
    coarseCands.push_back({clampedCurrY, evalCoarse(clampedCurrY)});

    std::sort(coarseCands.begin(), coarseCands.end(),
              [](const Candidate &a, const Candidate &b) { return a.score < b.score; });

    // Collect fine candidate positions: top 14 overall + top 6 strictly inside existing + top 8 strictly extending
    std::set<int> fineYs;
    int addedOverall = 0, addedExisting = 0, addedExtend = 0;
    for (const auto &c : coarseCands) {
        bool isExisting = (c.candY <= maxExistingY);
        bool take = false;
        if (addedOverall < 14) {
            take = true;
            ++addedOverall;
        } else if (isExisting && addedExisting < 6) {
            take = true;
        } else if (!isExisting && addedExtend < 8) {
            take = true;
        }
        if (isExisting) ++addedExisting;
        else ++addedExtend;

        if (take) {
            for (int off = -2; off <= 2; ++off) {
                int y = c.candY + off;
                if (y >= minCandY && y <= maxExtendY) {
                    fineYs.insert(y);
                }
            }
        }
        if (addedOverall >= 14 && addedExisting >= 6 && addedExtend >= 8) break;
    }
    fineYs.insert(clampedCurrY);

    // Stage 2: 2x2-Smoothed ZNCC Fine Verification (Subpixel-proof & Sparse-background-proof!)
    auto isValidMatch = [&](const VerifyMetrics &vm, int overlapH, int candY) -> bool {
        if (vm.hasTexture) {
            // ZNCC >= 0.87 completely rejects unrelated or periodic fake matches while cleanly accepting
            // 1.5x fractional-scaled subpixel-shifted real scrolls (~0.93-0.99)!
            return (vm.zncc >= 0.87 && vm.mad <= 16.0)
                || (vm.zncc >= 0.92 && vm.mad <= 24.0);
        } else {
            // Nearly solid/blank overlap: refuse ambiguous large extension jumps
            bool isExtension = (candY > maxExistingY);
            int stepFromCurr = std::abs(candY - m_currentViewportY);
            if (isExtension && stepFromCurr > activeH / 4) {
                return false;
            }
            return (vm.mad <= 2.0 && overlapH >= activeH / 2);
        }
    };

    int bestExistY = -1;
    double bestExistScore = std::numeric_limits<double>::max();
    VerifyMetrics bestExistMetrics;

    int bestExtendY = -1;
    double bestExtendScore = std::numeric_limits<double>::max();
    VerifyMetrics bestExtendMetrics;

    for (int candY : fineYs) {
        const int overlapH = std::min(activeH, anchorEnd - candY);
        VerifyMetrics vm = verifyOverlapZNCC(m_canvas, candY, curr, activeTop, overlapH, xStart, xEnd, colMask);

        if (!isValidMatch(vm, overlapH, candY)) {
            continue;
        }

        // Combined score (lower is better): dominated by (1 - ZNCC) and MAD
        double overlapPenalty = 0.5 * (1.0 - double(overlapH) / double(activeH));
        double score = (1.0 - vm.zncc) * 100.0 + vm.mad * 0.8 + overlapPenalty;

        if (candY <= maxExistingY) {
            if (score < bestExistScore) {
                bestExistScore = score;
                bestExistY = candY;
                bestExistMetrics = vm;
            }
        } else {
            if (score < bestExtendScore) {
                bestExtendScore = score;
                bestExtendY = candY;
                bestExtendMetrics = vm;
            }
        }
    }

    // Decision Logic:
    // If curr matches an ALREADY-CAPTURED position cleanly, NEVER grow the canvas!
    bool chooseExisting = false;
    if (bestExistY >= 0) {
        if (bestExtendY < 0 || bestExistScore <= bestExtendScore + 2.0) {
            chooseExisting = true;
        }
    }

    if (chooseExisting) {
        int prevY = m_currentViewportY;
        m_currentViewportY = bestExistY;
        res.totalHeight = totalHeight();
        res.confidence = bestExistMetrics.zncc;

        if (std::abs(bestExistY - prevY) <= 2) {
            res.status = StitchStatus::NoChange;
        } else if (bestExistY < prevY) {
            res.status = StitchStatus::ScrolledUp;
        } else {
            res.status = StitchStatus::AlreadyCaptured;
        }
        return res;
    }

    if (bestExtendY < 0) {
        res.status = StitchStatus::TooFast;
        res.totalHeight = totalHeight();
        res.confidence = 0.0;
        return res;
    }

    // Verified genuine downward extension past anchorEnd!
    const int appendDy = (bestExtendY + activeH) - anchorEnd;
    if (appendDy <= 0) {
        m_currentViewportY = std::clamp(bestExtendY, minCandY, maxExistingY);
        res.status = StitchStatus::NoChange;
        res.totalHeight = totalHeight();
        return res;
    }

    // Commit sticky header/footer & active scrolling column mask once first real extension is confirmed
    if (!m_stickyLocked) {
        m_stickyTop = candTop;
        m_stickyBottom = candBottom;
        m_activeColMask = candColMask;
        m_usedBodyHeight = m_frameHeight - m_stickyBottom;
        m_canvasSigs.resize(m_usedBodyHeight);
        m_stickyLocked = true;
        qDebug() << "[ScrollStitcher] Locked layout: stickyTop=" << m_stickyTop
                 << "stickyBottom=" << m_stickyBottom << "activeBins=" << numActiveBins << "/" << kSigBins;
    }

    if (m_usedBodyHeight + appendDy + m_stickyBottom > kMaxCanvasHeight) {
        res.status = StitchStatus::MaxHeightReached;
        res.totalHeight = totalHeight();
        return res;
    }

    // Stage 3: Clean-Middle Compositing + Append newly revealed strip
    // Overwrite the lower/middle overlap [topKeep .. overlapH) in m_canvas with the corresponding
    // higher-up rows of `curr`. This automatically erases floating bottom UI overlays
    // (such as chat web apps' "scroll to bottom ↓" button, floating toolbars, or footer shadows)
    // as soon as the content scrolls upward past them, while `topKeep` protects the top edge!
    ensureCanvasCapacity(m_usedBodyHeight + appendDy);

    const int overlapH = activeH - appendDy;
    const int bytesPerRow = m_width * 4;

    const int topKeep = std::min(overlapH / 3, 56);
    if (overlapH > topKeep) {
        for (int i = topKeep; i < overlapH; ++i) {
            int dstY = bestExtendY + i;
            if (dstY >= m_stickyTop && dstY < m_usedBodyHeight) {
                std::memcpy(m_canvas.scanLine(dstY),
                            curr.constScanLine(activeTop + i),
                            bytesPerRow);
                m_canvasSigs[dstY] = currSigs[activeTop + i];
            }
        }
    }

    const int currNewStart = activeBottom - appendDy;
    m_canvasSigs.resize(m_usedBodyHeight + appendDy);
    for (int i = 0; i < appendDy; ++i) {
        std::memcpy(m_canvas.scanLine(m_usedBodyHeight + i),
                    curr.constScanLine(currNewStart + i),
                    bytesPerRow);
        m_canvasSigs[m_usedBodyHeight + i] = currSigs[currNewStart + i];
    }

    m_usedBodyHeight += appendDy;
    m_currentViewportY = bestExtendY;
    m_lastAcceptedFrame = curr;
    m_lastAcceptedSigs = std::move(currSigs);
    m_framesStitched++;

    res.status = StitchStatus::Stitched;
    res.deltaY = appendDy;
    res.totalHeight = totalHeight();
    res.confidence = bestExtendMetrics.zncc;
    return res;
}

QImage ScrollStitcher::resultImage() const {
    if (m_usedBodyHeight <= 0 || m_canvas.isNull()) {
        return QImage();
    }

    const int finalH = totalHeight();
    QImage out(m_width, finalH, QImage::Format_RGB32);
    const int bytesPerRow = m_width * 4;

    for (int y = 0; y < m_usedBodyHeight; ++y) {
        std::memcpy(out.scanLine(y), m_canvas.constScanLine(y), bytesPerRow);
    }

    if (m_stickyBottom > 0 && !m_lastAcceptedFrame.isNull()) {
        int footerStartSrc = m_frameHeight - m_stickyBottom;
        for (int i = 0; i < m_stickyBottom; ++i) {
            std::memcpy(out.scanLine(m_usedBodyHeight + i),
                        m_lastAcceptedFrame.constScanLine(footerStartSrc + i),
                        bytesPerRow);
        }
    }

    return out;
}

QImage ScrollStitcher::previewImage(int targetWidth) const {
    if (m_usedBodyHeight <= 0 || m_canvas.isNull() || targetWidth <= 0) {
        return QImage();
    }
    const int finalH = totalHeight();
    const int targetH = std::max(1, qRound(double(finalH) * double(targetWidth) / double(m_width)));

    QImage out(targetWidth, targetH, QImage::Format_RGB32);
    const double scaleX = double(m_width) / double(targetWidth);
    const double scaleY = double(finalH) / double(targetH);
    const int footerStartSrc = m_frameHeight - m_stickyBottom;

    auto getSrcRow = [&](int sy) -> const uchar * {
        if (sy < m_usedBodyHeight) {
            return m_canvas.constScanLine(sy);
        }
        int fy = footerStartSrc + (sy - m_usedBodyHeight);
        fy = std::clamp(fy, 0, m_frameHeight - 1);
        return m_lastAcceptedFrame.constScanLine(fy);
    };

    for (int dy = 0; dy < targetH; ++dy) {
        int sy0 = std::min(finalH - 1, int(dy * scaleY));
        int sy1 = std::min(finalH - 1, int((dy + 0.5) * scaleY));
        const uchar *r0 = getSrcRow(sy0);
        const uchar *r1 = getSrcRow(sy1);
        uchar *dstRow = out.scanLine(dy);

        for (int dx = 0; dx < targetWidth; ++dx) {
            int sx0 = std::min(m_width - 1, int(dx * scaleX));
            int sx1 = std::min(m_width - 1, int((dx + 0.5) * scaleX));
            const uchar *p00 = r0 + sx0 * 4;
            const uchar *p01 = r0 + sx1 * 4;
            const uchar *p10 = r1 + sx0 * 4;
            const uchar *p11 = r1 + sx1 * 4;

            uchar *dst = dstRow + dx * 4;
            dst[0] = static_cast<uchar>((int(p00[0]) + int(p01[0]) + int(p10[0]) + int(p11[0])) >> 2);
            dst[1] = static_cast<uchar>((int(p00[1]) + int(p01[1]) + int(p10[1]) + int(p11[1])) >> 2);
            dst[2] = static_cast<uchar>((int(p00[2]) + int(p01[2]) + int(p10[2]) + int(p11[2])) >> 2);
            dst[3] = 255;
        }
    }
    return out;
}
