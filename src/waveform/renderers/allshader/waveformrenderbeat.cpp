#include "waveform/renderers/allshader/waveformrenderbeat.h"

#include <QDomNode>
#include <algorithm>
#include <vector>

#include "engine/engine.h"
#include "waveform/renderers/allshader/digitsrenderer.h"
#include "moc_waveformrenderbeat.cpp"
#include "rendergraph/geometry.h"
#include "rendergraph/material/unicolormaterial.h"
#include "rendergraph/vertexupdaters/vertexupdater.h"
#include "skin/legacy/skincontext.h"
#include "track/track.h"
#include "waveform/renderers/waveformwidgetrenderer.h"
#include "waveform/waveform.h"
#include "waveform/waveformwidgetfactory.h"
#include "widget/wskincolor.h"

using namespace rendergraph;

namespace allshader {

WaveformRenderBeat::WaveformRenderBeat(WaveformWidgetRenderer* waveformWidget,
        ::WaveformRendererAbstract::PositionSource type)
        : ::WaveformRendererAbstract(waveformWidget),
          m_isSlipRenderer(type == ::WaveformRendererAbstract::Slip) {
    initForRectangles<UniColorMaterial>(0);
    setUsePreprocess(true);
    if (!m_isSlipRenderer) {
        auto pNode = std::make_unique<DigitsRenderNode>();
        m_pBarNumbers = pNode.get();
        appendChildNode(std::move(pNode));
    }
}

void WaveformRenderBeat::setup(const QDomNode& node, const SkinContext& skinContext) {
    m_color = QColor(skinContext.selectString(node, QStringLiteral("BeatColor")));
    m_color = WSkinColor::getCorrectColor(m_color).toRgb();
}

void WaveformRenderBeat::draw(QPainter* painter, QPaintEvent* event) {
    Q_UNUSED(painter);
    Q_UNUSED(event);
    DEBUG_ASSERT(false);
}

void WaveformRenderBeat::preprocess() {
    if (!preprocessInner()) {
        geometry().allocate(0);
        markDirtyGeometry();
        if (m_pBarNumbers) {
            m_pBarNumbers->clear();
        }
    }
}

bool WaveformRenderBeat::preprocessInner() {
    const TrackPointer trackInfo = m_pWaveformRenderer->getTrackInfo();

    if (!trackInfo || (m_isSlipRenderer && !m_pWaveformRenderer->isSlipActive())) {
        return false;
    }

#ifdef __STEM__
    const bool isStemTrack = trackInfo && trackInfo->hasStem() &&
            trackInfo->getWaveform() && trackInfo->getWaveform()->hasStem();
    const bool splitStemTracks = isStemTrack &&
            WaveformWidgetFactory::instance()->isStemSplitTracks();
#else
    constexpr bool splitStemTracks = false;
#endif

    auto positionType = m_isSlipRenderer ? ::WaveformRendererAbstract::Slip
                                         : ::WaveformRendererAbstract::Play;

    mixxx::BeatsPointer trackBeats = trackInfo->getBeats();
    if (!trackBeats) {
        return false;
    }

    int alpha = m_pWaveformRenderer->getBeatGridAlpha();
    if (alpha == 0) {
        return false;
    }

    const qreal devicePixelRatio = m_pWaveformRenderer->getDevicePixelRatio();

    m_color.setAlphaF(alpha / 100.0f);

    const double trackSamples = m_pWaveformRenderer->getTrackSamples();
    if (trackSamples <= 0.0) {
        return false;
    }

    const double firstDisplayedPosition =
            m_pWaveformRenderer->getFirstDisplayedPosition(positionType);
    const double lastDisplayedPosition =
            m_pWaveformRenderer->getLastDisplayedPosition(positionType);

    const auto startPosition = mixxx::audio::FramePos::fromEngineSamplePos(
            firstDisplayedPosition * trackSamples);
    const auto endPosition = mixxx::audio::FramePos::fromEngineSamplePos(
            lastDisplayedPosition * trackSamples);

    if (!startPosition.isValid() || !endPosition.isValid()) {
        return false;
    }

    const float rendererBreadth = m_pWaveformRenderer->getBreadth();

    const int numVerticesPerLine = 6; // 2 triangles

    // Count the number of beats in the range to reserve space in the m_vertices vector.
    // Note that we could also use
    //   int numBearsInRange = trackBeats->numBeatsInRange(startPosition, endPosition);
    // for this, but there have been reports of that method failing with a DEBUG_ASSERT.
    int numBeatsInRange = 0;
    for (auto it = trackBeats->iteratorFrom(startPosition);
            it != trackBeats->cend() && *it <= endPosition;
            ++it) {
        numBeatsInRange++;
    }

    // Donkinnn DJ, Serato style:
    //  - plain beats are short ticks at the top and bottom edge,
    //  - every bar (4 beats) is a full-height line with its bar number,
    //  - every phrase (4 bars) is a thicker full-height line.
    // Bars are counted from the first beat marker of the grid (bar 1).
    constexpr int kBeatsPerBar = 4;
    constexpr int kBeatsPerPhrase = 16;
    const auto firstMarker = trackBeats->cfirstmarker();
    const bool serato = !(m_isSlipRenderer && splitStemTracks);

    const int numBoxesPerBeat = serato ? 2
            : mixxx::kMaxSupportedStems;
    const int reserved = numBeatsInRange * numVerticesPerLine * numBoxesPerBeat;
    geometry().allocate(reserved);

    VertexUpdater vertexUpdater{geometry().vertexDataAs<Geometry::Point2D>()};

    const float boxBreadth = splitStemTracks
            ? rendererBreadth / static_cast<float>(mixxx::kMaxSupportedStems)
            : rendererBreadth;
    const float lineBreadth = m_isSlipRenderer ? rendererBreadth / 2 : rendererBreadth;
    const float tickLength = std::max(6.f, lineBreadth * 0.12f);

    std::vector<std::pair<float, int>> bars;
    float firstBarX = -1.f;
    float lastBarX = -1.f;

    for (auto it = trackBeats->iteratorFrom(startPosition);
            it != trackBeats->cend() && *it <= endPosition;
            ++it) {
        double beatPosition = it->toEngineSamplePos();
        double xBeatPoint =
                m_pWaveformRenderer->transformSamplePositionInRendererWorld(
                        beatPosition, positionType);

        xBeatPoint = qRound(xBeatPoint * devicePixelRatio) / devicePixelRatio;
        const float x = static_cast<float>(xBeatPoint);

        if (!serato) {
            for (int stemIdx = 0; stemIdx < mixxx::kMaxSupportedStems; ++stemIdx) {
                const float posy1 = stemIdx * boxBreadth;
                const float posy2 = posy1 + boxBreadth / 2.f;
                vertexUpdater.addRectangle({x, posy1}, {x + 1.f, posy2});
            }
            continue;
        }

        const int beatIndex = it - firstMarker;
        const int beatInPhrase =
                ((beatIndex % kBeatsPerPhrase) + kBeatsPerPhrase) % kBeatsPerPhrase;
        if (beatInPhrase == 0) {
            vertexUpdater.addRectangle({x - 1.f, 0.f}, {x + 2.f, lineBreadth});
            vertexUpdater.addRectangle({x, 0.f}, {x, 0.f});
        } else if (beatInPhrase % kBeatsPerBar == 0) {
            vertexUpdater.addRectangle({x, 0.f}, {x + 1.f, lineBreadth});
            vertexUpdater.addRectangle({x, 0.f}, {x, 0.f});
        } else {
            vertexUpdater.addRectangle({x, 0.f}, {x + 1.f, tickLength});
            vertexUpdater.addRectangle({x, lineBreadth - tickLength}, {x + 1.f, lineBreadth});
        }
        if (beatInPhrase % kBeatsPerBar == 0 && beatIndex >= 0) {
            const int barNumber = beatIndex / kBeatsPerBar + 1;
            bars.emplace_back(x, barNumber);
            if (firstBarX < 0.f) {
                firstBarX = x;
            }
            lastBarX = x;
        }
    }

    if (m_pBarNumbers) {
        m_pBarNumbers->updateTexture(m_pWaveformRenderer->getContext(),
                10.f,
                std::max(12.f, rendererBreadth * 0.18f),
                devicePixelRatio);
        // Only number as many bars as fit: every bar, or every 2nd, 4th ...
        int step = 1;
        if (bars.size() > 1) {
            const float spacing = (lastBarX - firstBarX) / static_cast<float>(bars.size() - 1);
            while (spacing * step < 34.f && step < 64) {
                step *= 2;
            }
        }
        std::vector<std::pair<float, QString>> labels;
        for (const auto& [barX, barNumber] : bars) {
            if ((barNumber - 1) % step == 0) {
                labels.emplace_back(barX + 3.f, QString::number(barNumber));
            }
        }
        m_pBarNumbers->updateLabels(labels, 1.f);
    }
    markDirtyGeometry();

    DEBUG_ASSERT(reserved == vertexUpdater.index());

    material().setUniform(1, m_color);
    markDirtyMaterial();

    return true;
}

} // namespace allshader
