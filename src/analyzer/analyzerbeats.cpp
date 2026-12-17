#include "analyzer/analyzerbeats.h"

#include <algorithm>
#include <cmath>

#include <QHash>
#include <QString>
#include <QVector>
#include <QtDebug>

#include "analyzer/analyzertrack.h"
#include "analyzer/constants.h"
#include "analyzer/plugins/analyzerqueenmarybeats.h"
#include "analyzer/plugins/analyzersoundtouchbeats.h"
#include "library/rekordbox/rekordboxconstants.h"
#include "track/beatfactory.h"
#include "track/track.h"

// static
QList<mixxx::AnalyzerPluginInfo> AnalyzerBeats::availablePlugins() {
    QList<mixxx::AnalyzerPluginInfo> plugins;
    // First one below is the default
    plugins.append(mixxx::AnalyzerQueenMaryBeats::pluginInfo());
    plugins.append(mixxx::AnalyzerSoundTouchBeats::pluginInfo());
    return plugins;
}

// static
mixxx::AnalyzerPluginInfo AnalyzerBeats::defaultPlugin() {
    const auto plugins = availablePlugins();
    DEBUG_ASSERT(!plugins.isEmpty());
    return plugins.at(0);
}

AnalyzerBeats::AnalyzerBeats(UserSettingsPointer pConfig, bool enforceBpmDetection)
        : m_bpmSettings(pConfig),
          m_enforceBpmDetection(enforceBpmDetection),
          m_bPreferencesReanalyzeOldBpm(false),
          m_bPreferencesReanalyzeImported(false),
          m_bPreferencesFixedTempo(true),
          m_bPreferencesFastAnalysis(false),
          m_maxFramesToProcess(0),
          m_currentFrame(0) {
}

bool AnalyzerBeats::initialize(const AnalyzerTrack& track,
        mixxx::audio::SampleRate sampleRate,
        mixxx::audio::ChannelCount channelCount,
        SINT frameLength) {
    if (frameLength <= 0) {
        return false;
    }

    bool bPreferencesBeatDetectionEnabled =
            m_enforceBpmDetection || m_bpmSettings.getBpmDetectionEnabled();
    if (!bPreferencesBeatDetectionEnabled) {
        qDebug() << "Beat calculation is deactivated";
        return false;
    }

    bool bpmLock = track.getTrack()->isBpmLocked();
    if (bpmLock) {
        qDebug() << "Track is BpmLocked: Beat calculation will not start";
        return false;
    }

    m_bPreferencesFixedTempo = track.getOptions().useFixedTempo.value_or(
            m_bpmSettings.getFixedTempoAssumption());
    m_bPreferencesReanalyzeOldBpm = m_bpmSettings.getReanalyzeWhenSettingsChange();
    m_bPreferencesReanalyzeImported = m_bpmSettings.getReanalyzeImported();
    m_bPreferencesFastAnalysis = m_bpmSettings.getFastAnalysis();

    const auto plugins = availablePlugins();
    if (!plugins.isEmpty()) {
        m_pluginId = defaultPlugin().id();
        QString pluginId = m_bpmSettings.getBeatPluginId();
        for (const auto& info : plugins) {
            if (info.id() == pluginId) {
                m_pluginId = pluginId; // configured Plug-In available
                break;
            }
        }
    }

    qDebug() << "AnalyzerBeats preference settings:"
             << "\nPlugin:" << m_pluginId
             << "\nFixed tempo assumption:" << m_bPreferencesFixedTempo
             << "\nRe-analyze when settings change:" << m_bPreferencesReanalyzeOldBpm
             << "\nRe-analyze imported from other software:" << m_bPreferencesReanalyzeImported
             << "\nFast analysis:" << m_bPreferencesFastAnalysis;

    m_sampleRate = sampleRate;
    m_channelCount = channelCount;
    // In fast analysis mode, skip processing after
    // kFastAnalysisSecondsToAnalyze seconds are analyzed.
    if (m_bPreferencesFastAnalysis) {
        m_maxFramesToProcess =
                mixxx::kFastAnalysisSecondsToAnalyze * m_sampleRate;
    } else {
        m_maxFramesToProcess = frameLength;
    }
    m_currentFrame = 0;
    resetKickDetector();

    // if we can load a stored track don't reanalyze it
    bool bShouldAnalyze = shouldAnalyze(track.getTrack());

    DEBUG_ASSERT(!m_pPlugin);
    if (bShouldAnalyze) {
        if (m_pluginId == mixxx::AnalyzerQueenMaryBeats::pluginInfo().id()) {
            m_pPlugin = std::make_unique<mixxx::AnalyzerQueenMaryBeats>();
        } else if (m_pluginId == mixxx::AnalyzerSoundTouchBeats::pluginInfo().id()) {
            m_pPlugin = std::make_unique<mixxx::AnalyzerSoundTouchBeats>();
        } else {
            // This must not happen, because we have already verified above
            // that the PlugInId is valid
            DEBUG_ASSERT(false);
        }

        if (m_pPlugin) {
            if (m_pPlugin->initialize(m_sampleRate)) {
                qDebug() << "Beat calculation started with plugin" << m_pluginId;
            } else {
                qDebug() << "Beat calculation will not start.";
                m_pPlugin.reset();
                bShouldAnalyze = false;
            }
        } else {
            bShouldAnalyze = false;
        }
    }
    return bShouldAnalyze;
}

bool AnalyzerBeats::shouldAnalyze(TrackPointer pTrack) const {
    bool bpmLock = pTrack->isBpmLocked();
    if (bpmLock) {
        qDebug() << "Track is BpmLocked: Beat calculation will not start";
        return false;
    }

    QString pluginID = m_bpmSettings.getBeatPluginId();
    if (pluginID.isEmpty()) {
        pluginID = defaultPlugin().id();
    }

    // If the track already has a Beats object then we need to decide whether to
    // analyze this track or not.
    const mixxx::BeatsPointer pBeats = pTrack->getBeats();
    if (!pBeats) {
        return true;
    }
    if (!pBeats->getBpmInRange(mixxx::audio::kStartFramePos,
                       mixxx::audio::FramePos{
                               pTrack->getDuration() * pBeats->getSampleRate()})
                    .isValid()) {
        // Tracks with an invalid bpm <= 0 should be re-analyzed,
        // independent of the preference settings. We expect that
        // all tracks have a bpm > 0 when analyzed. Users that want
        // to keep their zero bpm tracks could lock them to prevent
        // this re-analysis (see the check above).
        qDebug() << "Re-analyzing track with invalid BPM despite preference settings.";
        return true;
    }

    QString subVersion = pBeats->getSubVersion();
    if (subVersion == mixxx::rekordboxconstants::beatsSubversion) {
        return m_bPreferencesReanalyzeImported;
    }

    if (subVersion.isEmpty() && pBeats->firstBeat() <= mixxx::audio::kStartFramePos &&
            m_pluginId != mixxx::AnalyzerSoundTouchBeats::pluginInfo().id()) {
        // This happens if the beat grid was created from the metadata BPM value.
        qDebug() << "First beat is 0 for grid so analyzing track to find first beat.";
        return true;
    }

    QString version = pBeats->getVersion();
    QHash<QString, QString> extraVersionInfo = getExtraVersionInfo(
            pluginID,
            m_bPreferencesFastAnalysis);
    QString newVersion = BeatFactory::getPreferredVersion(
            m_bPreferencesFixedTempo);
    QString newSubVersion = BeatFactory::getPreferredSubVersion(
            extraVersionInfo);

    if (version == newVersion && subVersion == newSubVersion) {
        // If the version and settings have not changed then if the world is
        // sane, re-analyzing will do nothing.
        return false;
    }
    // Beat grid exists but version and settings differ
    if (!m_bPreferencesReanalyzeOldBpm) {
        qDebug() << "Beat calculation skips analyzing because the track has"
                << "a BPM computed by a previous Mixxx version and user"
                << "preferences indicate we should not change it.";
        return false;
    }

    return true;
}

bool AnalyzerBeats::processSamples(const CSAMPLE* pIn, SINT count) {
    VERIFY_OR_DEBUG_ASSERT(m_pPlugin) {
        return false;
    }

    SINT numFrames = count / m_channelCount;
    const CSAMPLE* pBeatInput = pIn;
    CSAMPLE* pDrumChannel = nullptr;

    if (m_channelCount == mixxx::audio::ChannelCount::stem()) {
        // We have an 8 channel soundsource. The only implemented soundsource with
        // 8ch is the NI STEM file format.
        // TODO: If we add other soundsources with 8ch, we need to rework this condition.
        //
        // For NI STEM we mix all the stems together except the first one,
        // which contains drums or beats by convention.
        count = numFrames * mixxx::audio::ChannelCount::stereo();
        pDrumChannel = SampleUtil::alloc(count);

        VERIFY_OR_DEBUG_ASSERT(pDrumChannel) {
            return false;
        }

        if (m_bpmSettings.getStemStrategy() == BeatDetectionSettings::StemStrategy::Enforced) {
            SampleUtil::copyOneStereoFromMulti(pDrumChannel, pIn, numFrames, m_channelCount, 0);
        } else {
            SampleUtil::mixMultichannelToStereo(pDrumChannel, pIn, numFrames, m_channelCount);
        }

        pBeatInput = pDrumChannel;
    } else if (m_channelCount > mixxx::audio::ChannelCount::stereo()) {
        DEBUG_ASSERT(!"Unsupported channel count");
        return false;
    }

    m_currentFrame += numFrames;
    if (m_currentFrame > m_maxFramesToProcess) {
        return true; // silently ignore all remaining samples
    }

    processKickBand(pBeatInput, numFrames);
    bool ret = m_pPlugin->processSamples(pBeatInput, count);
    if (pDrumChannel) {
        SampleUtil::free(pDrumChannel);
    }
    return ret;
}

void AnalyzerBeats::cleanup() {
    m_pPlugin.reset();
}

void AnalyzerBeats::storeResults(TrackPointer pTrack) {
    VERIFY_OR_DEBUG_ASSERT(m_pPlugin) {
        return;
    }

    if (!m_pPlugin->finalize()) {
        qWarning() << "Beat/BPM analysis failed";
        return;
    }

    mixxx::BeatsPointer pBeats;
    if (m_pPlugin->supportsBeatTracking()) {
        QVector<mixxx::audio::FramePos> beats = m_pPlugin->getBeats();
        QHash<QString, QString> extraVersionInfo = getExtraVersionInfo(
                m_pluginId, m_bPreferencesFastAnalysis);
        pBeats = BeatFactory::makePreferredBeats(
                beats,
                extraVersionInfo,
                m_bPreferencesFixedTempo,
                m_sampleRate);
        qDebug() << "AnalyzerBeats plugin detected" << beats.size()
                 << "beats. Predominant BPM:"
                 << (pBeats ? pBeats->getBpmInRange(
                                      mixxx::audio::kStartFramePos,
                                      mixxx::audio::FramePos{
                                              pTrack->getDuration() *
                                              pBeats->getSampleRate()})
                            : mixxx::Bpm());
    } else {
        mixxx::Bpm bpm = m_pPlugin->getBpm();
        qDebug() << "AnalyzerBeats plugin detected constant BPM: " << bpm;
        pBeats = mixxx::Beats::fromConstTempo(m_sampleRate, mixxx::audio::kStartFramePos, bpm);
    }

    pBeats = foldIntoBpmRange(pBeats, pTrack->getDuration());
    pBeats = fixOffbeatPhase(pBeats);
    pBeats = lockGridToKicks(pBeats);
    if (pBeats) {
        qInfo() << "AnalyzerBeats: final grid for" << pTrack->getTitle()
                << "bpm" << pBeats->getBpmInRange(mixxx::audio::kStartFramePos,
                                    mixxx::audio::FramePos{pTrack->getDuration() *
                                            pBeats->getSampleRate()})
                                    .value()
                << "bar 1 at frame" << (*pBeats->cfirstmarker()).value();
    }
    pTrack->trySetBeats(pBeats);
}

namespace {
// RBJ cookbook 2nd-order filter coefficients.
void designBiquad(double* b0, double* b1, double* b2, double* a1, double* a2,
        bool highPass, double frequency, double sampleRate) {
    constexpr double kPi = 3.14159265358979323846;
    const double w0 = 2.0 * kPi * frequency / sampleRate;
    const double cosw0 = std::cos(w0);
    const double alpha = std::sin(w0) / (2.0 * 0.7071);
    const double a0 = 1.0 + alpha;
    if (highPass) {
        *b0 = (1.0 + cosw0) / 2.0 / a0;
        *b1 = -(1.0 + cosw0) / a0;
    } else {
        *b0 = (1.0 - cosw0) / 2.0 / a0;
        *b1 = (1.0 - cosw0) / a0;
    }
    *b2 = *b0;
    *a1 = -2.0 * cosw0 / a0;
    *a2 = (1.0 - alpha) / a0;
}
} // namespace

void AnalyzerBeats::resetKickDetector() {
    m_kickHighPass = Biquad{};
    m_kickLowPass = Biquad{};
    const double sampleRate = m_sampleRate.isValid() ? m_sampleRate.value() : 44100.0;
    designBiquad(&m_kickHighPass.b0, &m_kickHighPass.b1, &m_kickHighPass.b2,
            &m_kickHighPass.a1, &m_kickHighPass.a2, true, 100.0, sampleRate);
    designBiquad(&m_kickLowPass.b0, &m_kickLowPass.b1, &m_kickLowPass.b2,
            &m_kickLowPass.a1, &m_kickLowPass.a2, false, 300.0, sampleRate);
    m_kickEnergy = 0;
    m_fullEnergy = 0;
    m_kickFrames = 0;
    m_kickEnvelope.clear();
    m_fullEnvelope.clear();

    m_attackHighPass = Biquad{};
    m_bodyHighPass = Biquad{};
    m_bodyLowPass = Biquad{};
    designBiquad(&m_attackHighPass.b0, &m_attackHighPass.b1, &m_attackHighPass.b2,
            &m_attackHighPass.a1, &m_attackHighPass.a2, true, 1000.0, sampleRate);
    designBiquad(&m_bodyHighPass.b0, &m_bodyHighPass.b1, &m_bodyHighPass.b2,
            &m_bodyHighPass.a1, &m_bodyHighPass.a2, true, 40.0, sampleRate);
    designBiquad(&m_bodyLowPass.b0, &m_bodyLowPass.b1, &m_bodyLowPass.b2,
            &m_bodyLowPass.a1, &m_bodyLowPass.a2, false, 150.0, sampleRate);
    m_attackEnergy = 0;
    m_bodyEnergy = 0;
    m_attackFrames = 0;
    m_attackEnvelope.clear();
    m_bodyEnvelope.clear();
}

void AnalyzerBeats::processKickBand(const CSAMPLE* pStereo, SINT numFrames) {
    for (SINT i = 0; i < numFrames; ++i) {
        const double mono = 0.5 * (pStereo[2 * i] + pStereo[2 * i + 1]);
        const double band = m_kickLowPass.process(m_kickHighPass.process(mono));
        m_kickEnergy += band * band;
        m_fullEnergy += mono * mono;
        const double attack = m_attackHighPass.process(mono);
        const double body = m_bodyLowPass.process(m_bodyHighPass.process(mono));
        m_attackEnergy += attack * attack;
        m_bodyEnergy += body * body;
        if (++m_attackFrames == kAttackHopFrames) {
            m_attackEnvelope.push_back(static_cast<float>(m_attackEnergy / kAttackHopFrames));
            m_bodyEnvelope.push_back(static_cast<float>(m_bodyEnergy / kAttackHopFrames));
            m_attackEnergy = 0;
            m_bodyEnergy = 0;
            m_attackFrames = 0;
        }
        if (++m_kickFrames == kKickHopFrames) {
            m_kickEnvelope.push_back(static_cast<float>(
                    std::sqrt(m_kickEnergy / kKickHopFrames)));
            m_fullEnvelope.push_back(static_cast<float>(
                    std::sqrt(m_fullEnergy / kKickHopFrames)));
            m_kickEnergy = 0;
            m_fullEnergy = 0;
            m_kickFrames = 0;
        }
    }
}

// Hardbass, bounce and similar styles have a loud bass on every off-beat.
// The beat tracker sometimes locks onto that bass instead of the kick, which
// puts the grid half a beat out, and SYNC then lines up one track's kicks
// with the other track's bass. Compare how strongly the kick band starts
// on the grid's beats and halfway between them, and move the grid by half a
// beat if the in-between positions are clearly the kicks.
mixxx::BeatsPointer AnalyzerBeats::fixOffbeatPhase(mixxx::BeatsPointer pBeats) const {
    if (!pBeats || m_kickEnvelope.size() < 200) {
        return pBeats;
    }
    const auto& env = m_kickEnvelope;
    const auto envSize = static_cast<SINT>(env.size());
    auto onsetAround = [&](double frame) {
        const SINT center = static_cast<SINT>(frame / kKickHopFrames);
        float best = 0.f;
        for (SINT i = std::max<SINT>(1, center - 2); i <= std::min(envSize - 1, center + 2); ++i) {
            best = std::max(best, env[i] - env[i - 1]);
        }
        return std::max(best, 0.f);
    };

    double onBeat = 0;
    double offBeat = 0;
    double beatLength = 0;
    const auto endFrame = mixxx::audio::FramePos(
            static_cast<double>(envSize) * kKickHopFrames);
    auto it = pBeats->iteratorFrom(mixxx::audio::kStartFramePos);
    if (it == pBeats->cend()) {
        return pBeats;
    }
    auto previous = *it;
    ++it;
    for (; it != pBeats->cend() && *it < endFrame; ++it) {
        const auto current = *it;
        const double length = current - previous;
        onBeat += onsetAround(previous.value());
        offBeat += onsetAround(previous.value() + length / 2.0);
        beatLength = length;
        previous = current;
    }
    if (beatLength <= 0 || onBeat <= 0) {
        return pBeats;
    }

    // First check: where does the music start? Tracks made for DJing (and
    // most exports from a DAW) start on beat 1, so if the first sound lands
    // halfway between two grid beats the grid is on the off-beat.
    bool shiftHalfBeat = false;
    bool decided = false;
    const double musicStartFrame = findMusicStart();
    if (musicStartFrame >= 0) {
        const double firstBeat = pBeats->firstBeat().value();
        double phase = std::fmod(musicStartFrame - firstBeat, beatLength) / beatLength;
        if (phase < 0) {
            phase += 1.0;
        }
        qInfo() << "AnalyzerBeats: music starts at beat phase" << phase;
        if (phase > 0.3 && phase < 0.7) {
            shiftHalfBeat = true;
            decided = true;
        } else if (phase < 0.15 || phase > 0.85) {
            decided = true;
        }
    }

    // Second check, when the start is not clear: are the kicks on the grid
    // or halfway between?
    qInfo() << "AnalyzerBeats: kick band on grid" << onBeat << "half a beat later" << offBeat;
    if (!decided) {
        shiftHalfBeat = offBeat > 1.5 * onBeat;
    }
    if (shiftHalfBeat) {
        // Move back by half a beat when that keeps the first beat inside the
        // track, so bar 1 stays at the start of the track.
        const double halfBeat = beatLength / 2.0;
        const bool canMoveBack = pBeats->firstBeat().value() - halfBeat >= 0;
        const auto shifted = pBeats->tryTranslate(canMoveBack ? -halfBeat : halfBeat);
        if (shifted && *shifted) {
            qInfo() << "AnalyzerBeats: grid was on the off-beat, moved by half a beat";
            pBeats = *shifted;
        }
    }

    // Number the bars from where the music starts: put the grid's first
    // marker (bar 1) on the beat nearest to the start of the music.
    if (musicStartFrame >= 0 && pBeats->hasConstantTempo()) {
        const double firstBeat = pBeats->firstBeat().value();
        const double beatsFromFirst = std::round((musicStartFrame - firstBeat) / beatLength);
        double anchor = firstBeat + beatsFromFirst * beatLength;
        if (anchor < 0) {
            anchor += beatLength;
        }
        const mixxx::Bpm bpm = pBeats->getBpmInRange(mixxx::audio::kStartFramePos, endFrame);
        if (bpm.isValid()) {
            auto pAnchored = mixxx::Beats::fromConstTempo(pBeats->getSampleRate(),
                    mixxx::audio::FramePos(anchor),
                    bpm,
                    pBeats->getSubVersion());
            if (pAnchored) {
                pBeats = pAnchored;
            }
        }
    }
    return pBeats;
}

// The first moment the track is clearly not silent any more (a quiet intro
// counts), held for a few hops so a click does not count. Returns -1 if the
// track is silent.
double AnalyzerBeats::findMusicStart() const {
    if (m_fullEnvelope.empty()) {
        return -1.0;
    }
    const float peak = *std::max_element(m_fullEnvelope.begin(), m_fullEnvelope.end());
    if (peak <= 0.f) {
        return -1.0;
    }
    const float threshold = 0.03f * peak;
    for (auto it = m_fullEnvelope.begin(); it + 4 < m_fullEnvelope.end(); ++it) {
        if (std::all_of(it, it + 4, [threshold](float v) { return v > threshold; })) {
            return static_cast<double>(it - m_fullEnvelope.begin()) * kKickHopFrames;
        }
    }
    return -1.0;
}

// Put the grid exactly on the attack of the kicks.
//
// The beat tracker only gets the beat positions to within a few hundredths
// of a second, and how early or late it is differs from track to track. Two
// tracks whose grids are off by different amounts flam when SYNC lines the
// grids up, even though the BPM is identical. Other DJ software puts the
// grid on the start of the kick, so do the same here: over the whole track,
// add up how sharply the sound gets louder at every position near the grid
// beats, separately for the click of the kick (high band) and its body (low
// band), and move the grid to where both rise together most often. Only
// positions within 0.3 of a beat are considered, so the off-beat bass of
// hardbass and bounce (half a beat away) is never picked, and hi-hats in
// between lose because they have no low end.
mixxx::BeatsPointer AnalyzerBeats::lockGridToKicks(mixxx::BeatsPointer pBeats) const {
    if (!pBeats || !pBeats->hasConstantTempo() || m_attackEnvelope.size() < 1000) {
        return pBeats;
    }
    const auto envSize = static_cast<SINT>(m_attackEnvelope.size());
    const auto endFrame = mixxx::audio::FramePos(static_cast<double>(envSize) * kAttackHopFrames);
    const mixxx::Bpm bpm = pBeats->getBpmInRange(mixxx::audio::kStartFramePos, endFrame);
    if (!bpm.isValid()) {
        return pBeats;
    }
    const double beatLength = 60.0 * pBeats->getSampleRate().value() / bpm.value();
    const double firstBeat = pBeats->firstBeat().value();
    const SINT halfWindow = static_cast<SINT>(0.3 * beatLength / kAttackHopFrames);
    if (halfWindow < 2) {
        return pBeats;
    }

    auto risePerHop = [envSize](const std::vector<float>& env) {
        std::vector<float> rise(envSize, 0.f);
        for (SINT i = 1; i < envSize; ++i) {
            const double r = std::log(env[i] + 1e-9) - std::log(env[i - 1] + 1e-9);
            rise[i] = r > 0 ? static_cast<float>(r) : 0.f;
        }
        return rise;
    };
    const std::vector<float> attackRise = risePerHop(m_attackEnvelope);
    const std::vector<float> bodyRise = risePerHop(m_bodyEnvelope);

    std::vector<double> attackSum(2 * halfWindow + 1, 0.0);
    std::vector<double> bodySum(2 * halfWindow + 1, 0.0);
    for (double beat = firstBeat; beat / kAttackHopFrames + halfWindow + 1 < envSize;
            beat += beatLength) {
        const auto center = static_cast<SINT>(std::lround(beat / kAttackHopFrames));
        if (center - halfWindow < 1) {
            continue;
        }
        for (SINT j = -halfWindow; j <= halfWindow; ++j) {
            attackSum[j + halfWindow] += attackRise[center + j];
            bodySum[j + halfWindow] += bodyRise[center + j];
        }
    }
    // Smooth over a few hops: the click and the body of a kick do not rise in
    // exactly the same hop, and a single sharp hop must not outweigh a
    // broad, weaker bump elsewhere.
    auto smooth = [](const std::vector<double>& in) {
        constexpr double kKernel[] = {1, 2, 3, 2, 1};
        const auto size = static_cast<SINT>(in.size());
        std::vector<double> out(in.size(), 0.0);
        for (SINT i = 0; i < size; ++i) {
            for (SINT k = -2; k <= 2; ++k) {
                if (i + k >= 0 && i + k < size) {
                    out[i] += kKernel[k + 2] * in[i + k];
                }
            }
        }
        return out;
    };
    attackSum = smooth(attackSum);
    bodySum = smooth(bodySum);
    const double attackMax = *std::max_element(attackSum.begin(), attackSum.end());
    const double bodyMax = *std::max_element(bodySum.begin(), bodySum.end());
    if (attackMax <= 0 || bodyMax <= 0) {
        return pBeats;
    }
    std::vector<double> score(attackSum.size());
    double mean = 0;
    for (size_t i = 0; i < score.size(); ++i) {
        score[i] = attackSum[i] / attackMax + bodySum[i] / bodyMax;
        mean += score[i];
    }
    mean /= static_cast<double>(score.size());
    const auto best = static_cast<SINT>(
            std::max_element(score.begin(), score.end()) - score.begin());
    // Only move the grid when there is a clear common attack point.
    if (score[best] < 1.5 * mean) {
        qInfo() << "AnalyzerBeats: no clear kick attack, grid left as detected";
        return pBeats;
    }
    double fraction = 0;
    if (best > 0 && best + 1 < static_cast<SINT>(score.size())) {
        const double a = score[best - 1];
        const double b = score[best];
        const double c = score[best + 1];
        const double denominator = a - 2 * b + c;
        if (denominator < 0) {
            fraction = 0.5 * (a - c) / denominator;
        }
    }
    const double offsetFrames =
            (static_cast<double>(best - halfWindow) + fraction) * kAttackHopFrames;
    double anchor = firstBeat + offsetFrames;
    // Keep bar 1 on the beat nearest to where the music starts, like a track
    // laid out from bar 1 in a DAW.
    const double musicStart = findMusicStart();
    if (musicStart >= 0) {
        anchor += std::round((musicStart - anchor) / beatLength) * beatLength;
    }
    while (anchor < 0) {
        anchor += beatLength;
    }
    qInfo() << "AnalyzerBeats: grid moved onto the kick attack by"
            << offsetFrames / pBeats->getSampleRate().value() * 1000.0 << "ms";
    auto pLocked = mixxx::Beats::fromConstTempo(pBeats->getSampleRate(),
            mixxx::audio::FramePos(anchor),
            bpm,
            pBeats->getSubVersion());
    return pLocked ? pLocked : pBeats;
}

// Keep detected tempos inside a fixed range so fast tracks (hardbass,
// bounce, hard dance at 150-160 BPM) are never reported at half speed.
// The beat tracker often locks onto every other kick; doubling or halving
// the grid until it lands in [kMinBpm, kMaxBpm) picks the musical tempo.
// static
mixxx::BeatsPointer AnalyzerBeats::foldIntoBpmRange(
        mixxx::BeatsPointer pBeats, double durationSeconds) {
    constexpr double kMinBpm = 110.0;
    constexpr double kMaxBpm = 220.0;
    if (!pBeats || durationSeconds <= 0) {
        return pBeats;
    }
    // At most a few steps: each one doubles or halves the tempo.
    for (int i = 0; i < 4; ++i) {
        const mixxx::Bpm bpm = pBeats->getBpmInRange(
                mixxx::audio::kStartFramePos,
                mixxx::audio::FramePos{durationSeconds * pBeats->getSampleRate()});
        if (!bpm.isValid()) {
            return pBeats;
        }
        std::optional<mixxx::BeatsPointer> scaled;
        if (bpm.value() < kMinBpm) {
            scaled = pBeats->tryScale(mixxx::Beats::BpmScale::Double);
        } else if (bpm.value() >= kMaxBpm) {
            scaled = pBeats->tryScale(mixxx::Beats::BpmScale::Halve);
        } else {
            return pBeats;
        }
        if (!scaled || !*scaled) {
            return pBeats;
        }
        qDebug() << "AnalyzerBeats: moved BPM" << bpm << "into range"
                 << kMinBpm << "-" << kMaxBpm;
        pBeats = *scaled;
    }
    return pBeats;
}

// static
QHash<QString, QString> AnalyzerBeats::getExtraVersionInfo(
        const QString& pluginId, bool bPreferencesFastAnalysis) {
    QHash<QString, QString> extraVersionInfo;
    extraVersionInfo["vamp_plugin_id"] = pluginId;
    // Donkinnn DJ grid version: 3 = BPM range 110-220, off-beat fix, beat 1 at the start of the music.
    extraVersionInfo["donkinnn_grid"] = "5";
    if (bPreferencesFastAnalysis) {
        extraVersionInfo["fast_analysis"] = "1";
    }
    return extraVersionInfo;
}
