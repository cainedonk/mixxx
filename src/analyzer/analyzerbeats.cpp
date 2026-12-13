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
}

void AnalyzerBeats::processKickBand(const CSAMPLE* pStereo, SINT numFrames) {
    for (SINT i = 0; i < numFrames; ++i) {
        const double mono = 0.5 * (pStereo[2 * i] + pStereo[2 * i + 1]);
        const double band = m_kickLowPass.process(m_kickHighPass.process(mono));
        m_kickEnergy += band * band;
        m_fullEnergy += mono * mono;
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
    double musicStartFrame = -1.0;
    if (!m_fullEnvelope.empty()) {
        const float peak = *std::max_element(m_fullEnvelope.begin(), m_fullEnvelope.end());
        if (peak > 0.f) {
            // The first moment the track is clearly not silent any more
            // (a quiet intro counts), held for a few hops so a click does
            // not count.
            const float threshold = 0.03f * peak;
            auto firstSound = m_fullEnvelope.end();
            for (auto it = m_fullEnvelope.begin(); it + 4 < m_fullEnvelope.end(); ++it) {
                if (std::all_of(it, it + 4, [threshold](float v) { return v > threshold; })) {
                    firstSound = it;
                    break;
                }
            }
            if (firstSound != m_fullEnvelope.end()) {
                const double startFrame =
                        static_cast<double>(firstSound - m_fullEnvelope.begin()) *
                        kKickHopFrames;
                musicStartFrame = startFrame;
                const double firstBeat = pBeats->firstBeat().value();
                double phase = std::fmod(startFrame - firstBeat, beatLength) / beatLength;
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
    // marker (bar 1) on the beat nearest to the start of the music. When
    // the grid had to be moved by half a beat because of where the music
    // starts, put bar 1 exactly on the first sound.
    if (musicStartFrame >= 0 && pBeats->hasConstantTempo()) {
        const double firstBeat = pBeats->firstBeat().value();
        const double beatsFromFirst = std::round((musicStartFrame - firstBeat) / beatLength);
        double anchor = firstBeat + beatsFromFirst * beatLength;
        if (shiftHalfBeat && decided) {
            anchor = musicStartFrame;
        }
        anchor = std::max(anchor, 0.0);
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
    extraVersionInfo["donkinnn_grid"] = "4";
    if (bPreferencesFastAnalysis) {
        extraVersionInfo["fast_analysis"] = "1";
    }
    return extraVersionInfo;
}
