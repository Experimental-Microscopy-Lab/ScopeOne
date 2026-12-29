#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QElapsedTimer>
#include "scopeone/ScopeOneCore.h"

#include <QWidget>
#include <QStringList>
#include <memory>
#include <vector>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QSpinBox;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QListWidget;
class QTableWidget;
class QTimer;

namespace scopeone::ui
{
    class CollapsibleSection;

    class RecordingWidget : public QWidget
    {
        Q_OBJECT

    public:
        explicit RecordingWidget(scopeone::core::ScopeOneCore* core, QWidget* parent = nullptr);
        ~RecordingWidget() override;

        void setAvailableCameras(const QStringList& cameraIds);
        // One new frame of the target camera or of All, which reaches the gallery as a recording does
        bool snap(const QString& target, QString* errorMessage = nullptr);
        // Starts the recording, or stops the one that runs, as the start button does
        void toggleRecording() { onStartStopClicked(); }

    signals:
        // Storage that is too small for the recording, which the user should see at once
        void storageWarning(const QString& title, const QString& message);

    private:
        void onBrowseClicked();
        void onAutoNameClicked();
        void onStartStopClicked();

        void setupUI();
        void updateUiState();
        void updateStorageStatus();
        void updateStorageStatusText(qint64 availableBytes);
        void moveOrderItem(int delta);
        void updateSectionSummaries();
        void updatePlanSummary();
        QJsonObject captureSettings() const;
        void applySettings(const QJsonObject& object);
        void saveLastSettings() const;
        void restoreLastSettings();
        void syncOrderList();
        void refreshChannelGroups();
        QComboBox* makeChannelCameraCombo(const QString& selected);
        QPushButton* makeChannelColorButton(const QString& color);
        void addListedPosition(const QString& label, double x, double y, const QString& z);
        void fillPositionListFromGrid();
        void loadPositionList();
        void savePositionList();
        static void showChannelColor(QPushButton* button, const QString& color);
        void loadChannelPresets();
        void moveChannelRow(int delta);
        std::vector<scopeone::core::ChannelSetting> usedChannels() const;
        bool isChannelUsed(int row) const;
        scopeone::core::ChannelSetting channelAt(int row) const;
        QString positionCell(int row, int column) const;
        void applyFormatSettings(scopeone::core::ExperimentPlan& plan) const;
        QString getLastSaveDirectory() const;
        void setLastSaveDirectory(const QString& path);
        QString buildTimestampBaseName() const;
        QString normalizedBaseName() const;

        QStringList selectedCameraIds() const;
        qint64 plannedPositionCount() const;
        bool startRecording();

    private:
        QLabel* m_detectorLabel{nullptr};
        QComboBox* m_detectorCombo{nullptr};
        QLineEdit* m_saveDirLineEdit{nullptr};
        QPushButton* m_browseButton{nullptr};
        QLineEdit* m_fileNameLineEdit{nullptr};
        QPushButton* m_autoNameButton{nullptr};
        QCheckBox* m_compressionCheck{nullptr};
        QSpinBox* m_compressionLevelSpin{nullptr};
        QCheckBox* m_pyramidCheck{nullptr};
        QComboBox* m_formatCombo{nullptr};

        CollapsibleSection* m_timeSection{nullptr};
        CollapsibleSection* m_zSection{nullptr};
        CollapsibleSection* m_positionSection{nullptr};
        CollapsibleSection* m_channelSection{nullptr};
        CollapsibleSection* m_advancedSection{nullptr};

        QSpinBox* m_framesSpin{nullptr};
        QDoubleSpinBox* m_mdaIntervalSpin{nullptr};
        QListWidget* m_mdaOrderList{nullptr};
        QPushButton* m_mdaOrderUpButton{nullptr};
        QPushButton* m_mdaOrderDownButton{nullptr};
        QCheckBox* m_mdaEnableZCheck{nullptr};
        QDoubleSpinBox* m_mdaZStartSpin{nullptr};
        QDoubleSpinBox* m_mdaZStepSpin{nullptr};
        QSpinBox* m_mdaZCountSpin{nullptr};
        QCheckBox* m_mdaEnableXYCheck{nullptr};
        QCheckBox* m_mdaZRelativeCheck{nullptr};
        QCheckBox* m_keepShutterSlicesCheck{nullptr};
        QCheckBox* m_keepShutterChannelsCheck{nullptr};
        QTableWidget* m_positionTable{nullptr};
        QPushButton* m_positionMarkButton{nullptr};
        QPushButton* m_positionRemoveButton{nullptr};
        QPushButton* m_positionClearButton{nullptr};
        QPushButton* m_positionFromGridButton{nullptr};
        QPushButton* m_positionLoadButton{nullptr};
        QPushButton* m_positionSaveButton{nullptr};
        QCheckBox* m_hardwareSequencingCheck{nullptr};
        QLineEdit* m_commentLineEdit{nullptr};
        QCheckBox* m_mdaEnableChannelCheck{nullptr};
        QComboBox* m_channelGroupCombo{nullptr};
        QTableWidget* m_channelTable{nullptr};
        QPushButton* m_channelUpButton{nullptr};
        QPushButton* m_channelDownButton{nullptr};
        QDoubleSpinBox* m_mdaXStartSpin{nullptr};
        QDoubleSpinBox* m_mdaXStepSpin{nullptr};
        QSpinBox* m_mdaXCountSpin{nullptr};
        QDoubleSpinBox* m_mdaYStartSpin{nullptr};
        QDoubleSpinBox* m_mdaYStepSpin{nullptr};
        QSpinBox* m_mdaYCountSpin{nullptr};

        QCheckBox* m_burstModeCheck{nullptr};
        QSpinBox* m_burstCountSpin{nullptr};
        QDoubleSpinBox* m_burstIntervalSpin{nullptr};
        QComboBox* m_burstIntervalUnitCombo{nullptr};

        // Channel settings read from a saved protocol, applied when the presets are listed
        QString m_savedChannelGroup;
        QJsonArray m_savedChannels;

        QPushButton* m_startStopButton{nullptr};
        // Holds a running sequence before its next event, shown while one runs
        QPushButton* m_pauseButton{nullptr};
        QLabel* m_statusLabel{nullptr};
        QLabel* m_mdaStatusLabel{nullptr};
        QLabel* m_writerStatusLabel{nullptr};
        QLabel* m_frameCountLabel{nullptr};
        QLabel* m_burstCountLabel{nullptr};
        QLabel* m_storageStatusLabel{nullptr};
        QLabel* m_planSummaryLabel{nullptr};
        QProgressBar* m_progressBar{nullptr};
        QLabel* m_failureLabel{nullptr};
        QElapsedTimer m_runTimer;
        // Runs while the recording is paused; the pauses before it add up in m_pausedMs
        QElapsedTimer m_pauseTimer;
        qint64 m_pausedMs{0};
        QString m_phaseText;
        double m_summaryExposureMs{0.0};
        qint64 m_summaryExposureAtMs{0};
        QTimer* m_storageStatusTimer{nullptr};

        scopeone::core::ScopeOneCore* m_scopeonecore{nullptr};
        QStringList m_availableCameraIds;
        std::vector<int> m_orderPreference;
        bool m_isRecording{false};
        bool m_writerFinalizing{false};
        bool m_storageQueryPending{false};
        bool m_lowStorageWarned{false};
        qint64 m_warnedEstimate{0};
    };
}
