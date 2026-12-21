#pragma once

#include "scopeone/ScopeOneCore.h"

#include <QDialog>
#include <QString>

class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QLineEdit;
class QPushButton;

namespace scopeone::ui
{
    class CameraScaleDialog : public QDialog
    {
        Q_OBJECT

    public:
        explicit CameraScaleDialog(scopeone::core::ScopeOneCore* core,
                                   QWidget* parent = nullptr);

    private:
        void loadSelectedCamera();
        void applyScale();
        void calibrate();
        // The new preset is named after the group preset or the camera unless a name is typed
        void updateDefaultName();

        scopeone::core::ScopeOneCore* m_core{nullptr};
        QComboBox* m_cameraCombo{nullptr};
        // The name of the pixel size preset, empty for the default name of a new one
        QLineEdit* m_presetEdit{nullptr};
        // The config group a new preset holds for, shown while no preset holds for the camera
        QComboBox* m_groupCombo{nullptr};
        QDoubleSpinBox* m_pixelSizeSpinBox{nullptr};
        QLabel* m_statusLabel{nullptr};
        QPushButton* m_calibrateButton{nullptr};
        QPushButton* m_removeButton{nullptr};
    };
}
