#pragma once

#include <QHash>
#include <QList>
#include <memory>
#include <vector>

#include "analyzer/analyzer.h"
#include "analyzer/plugins/analyzerplugin.h"
#include "preferences/beatdetectionsettings.h"
#include "preferences/usersettings.h"

class AnalyzerBeats : public Analyzer {
  public:
    explicit AnalyzerBeats(
            UserSettingsPointer pConfig,
            bool enforceBpmDetection = false);
    ~AnalyzerBeats() override = default;

    static QList<mixxx::AnalyzerPluginInfo> availablePlugins();
    static mixxx::AnalyzerPluginInfo defaultPlugin();

    bool initialize(const AnalyzerTrack& track,
            mixxx::audio::SampleRate sampleRate,
            mixxx::audio::ChannelCount channelCount,
            SINT frameLength) override;
    bool processSamples(const CSAMPLE* pIn, SINT count) override;
    void storeResults(TrackPointer tio) override;
    void cleanup() override;

  private:
    bool shouldAnalyze(TrackPointer pTrack) const;
    static mixxx::BeatsPointer foldIntoBpmRange(
            mixxx::BeatsPointer pBeats, double durationSeconds);
    mixxx::BeatsPointer fixOffbeatPhase(mixxx::BeatsPointer pBeats) const;
    mixxx::BeatsPointer lockGridToKicks(mixxx::BeatsPointer pBeats) const;
    double findMusicStart() const;
    void resetKickDetector();
    void processKickBand(const CSAMPLE* pStereo, SINT numFrames);

    static QHash<QString, QString> getExtraVersionInfo(
            const QString& pluginId, bool bPreferencesFastAnalysis);

    BeatDetectionSettings m_bpmSettings;
    std::unique_ptr<mixxx::AnalyzerBeatsPlugin> m_pPlugin;
    const bool m_enforceBpmDetection;
    QString m_pluginId;
    bool m_bPreferencesReanalyzeOldBpm;
    bool m_bPreferencesReanalyzeImported;
    bool m_bPreferencesFixedTempo;
    bool m_bPreferencesFastAnalysis;

    mixxx::audio::SampleRate m_sampleRate;
    mixxx::audio::ChannelCount m_channelCount;
    SINT m_maxFramesToProcess;
    SINT m_currentFrame;

    // Donkinnn DJ: energy envelope of the kick drum band (100-300 Hz), used to
    // check that the beat grid sits on the kicks and not on the off-beat bass.
    struct Biquad {
        double b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
        double z1 = 0, z2 = 0;
        double process(double x) {
            const double y = b0 * x + z1;
            z1 = b1 * x - a1 * y + z2;
            z2 = b2 * x - a2 * y;
            return y;
        }
    };
    static constexpr SINT kKickHopFrames = 256;
    Biquad m_kickHighPass;
    Biquad m_kickLowPass;
    double m_kickEnergy = 0;
    double m_fullEnergy = 0;
    SINT m_kickFrames = 0;
    std::vector<float> m_kickEnvelope;
    // Energy envelope of the whole signal, used to find where the music starts.
    std::vector<float> m_fullEnvelope;
    // Fine-resolution envelopes used to put the grid exactly on the attack
    // of the kick: a high band (the click of the kick) and a low band (its
    // body).
    static constexpr SINT kAttackHopFrames = 64;
    Biquad m_attackHighPass;
    Biquad m_bodyHighPass;
    Biquad m_bodyLowPass;
    double m_attackEnergy = 0;
    double m_bodyEnergy = 0;
    SINT m_attackFrames = 0;
    std::vector<float> m_attackEnvelope;
    std::vector<float> m_bodyEnvelope;
};
