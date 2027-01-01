#include "CameraScaleDialog.h"

#include "tools/ToolContext.h"
#include "scopeone/ImageSceneModel.h"
#include "scopeone/ScopeOneCore.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QDir>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>
#include <QtGlobal>

#include <algorithm>
#include <cmath>
#include <limits>

namespace scopeone::ui
{
    namespace
    {
        using scopeone::core::ImageFrame;
        using scopeone::core::ScopeOneCore;
    }

    // Create the per camera image scale editor
    CameraScaleDialog::CameraScaleDialog(scopeone::core::ScopeOneCore* core,
                                         QWidget* parent)
        : QDialog(parent)
          , m_core(core)
    {
        if (!core)
        {
            qFatal("CameraScaleDialog requires ScopeOneCore");
        }

        setWindowTitle(tr("Scale"));
        auto* mainLayout = new QVBoxLayout(this);
        auto* formLayout = new QFormLayout();
        m_cameraCombo = new QComboBox(this);
        m_cameraCombo->addItems(m_core->cameraIds());
        formLayout->addRow(tr("Camera"), m_cameraCombo);
        m_presetEdit = new QLineEdit(this);
        m_presetEdit->setToolTip(tr("Pixel size preset of the configuration file, in the lines of Micro-Manager"));
        // Removes the preset that holds for the camera, with its lines in the cfg
        m_removeButton = new QPushButton(tr("Remove"), this);
        auto* presetRow = new QHBoxLayout();
        presetRow->addWidget(m_presetEdit, 1);
        presetRow->addWidget(m_removeButton);
        formLayout->addRow(tr("Preset"), presetRow);
        connect(m_removeButton, &QPushButton::clicked, this, [this]()
        {
            QString error;
            if (!m_core->setCameraPixelSize(m_cameraCombo->currentText().trimmed(), 0.0, std::nullopt, {}, {}, &error))
            {
                m_statusLabel->setText(error);
                m_statusLabel->setToolTip(error);
                return;
            }
            const QString removed = m_presetEdit->text();
            loadSelectedCamera();
            m_statusLabel->setText(tr("Removed preset %1").arg(removed));
        });
        m_groupCombo = new QComboBox(this);
        formLayout->addRow(tr("Bound to"), m_groupCombo);
        connect(m_groupCombo, &QComboBox::currentIndexChanged, this, &CameraScaleDialog::updateDefaultName);

        m_pixelSizeSpinBox = new QDoubleSpinBox(this);
        m_pixelSizeSpinBox->setRange(0.0, 1000000.0);
        m_pixelSizeSpinBox->setDecimals(6);
        m_pixelSizeSpinBox->setSingleStep(0.01);
        m_pixelSizeSpinBox->setSuffix(QStringLiteral(" µm/px"));
        m_pixelSizeSpinBox->setSpecialValueText(tr("Unset"));
        m_pixelSizeSpinBox->setKeyboardTracking(false);
        // Measures the pixel size with the XY stage, as the pixel calibrator of Micro-Manager does
        m_calibrateButton = new QPushButton(tr("Calibrate"), this);
        m_calibrateButton->setToolTip(tr("Move the XY stage, measure the image shift and set the pixel size "
                                         "and the camera to stage transform"));
        auto* pixelSizeRow = new QHBoxLayout();
        pixelSizeRow->addWidget(m_pixelSizeSpinBox, 1);
        pixelSizeRow->addWidget(m_calibrateButton);
        formLayout->addRow(tr("Pixel Size"), pixelSizeRow);
        connect(m_calibrateButton, &QPushButton::clicked, this, &CameraScaleDialog::calibrate);
        connect(m_core, &ScopeOneCore::operationFinished, this, [this](const ScopeOneCore::OperationStatus& status)
        {
            if (status.name != QStringLiteral("calibrate_stage") || m_calibrateButton->text() != tr("Cancel"))
            {
                return;
            }
            m_calibrateButton->setText(tr("Calibrate"));
            if (status.state != ScopeOneCore::OperationState::Completed)
            {
                m_statusLabel->setText(status.message);
                m_statusLabel->setToolTip(status.message);
                return;
            }
            loadSelectedCamera();
            const QJsonArray affine = status.result.value(QStringLiteral("affine")).toArray();
            const double rotation = qRadiansToDegrees(std::atan2(affine.at(2).toDouble(), affine.at(0).toDouble()));
            m_statusLabel->setText(tr("Calibrated, image rotated %1°").arg(rotation, 0, 'f', 1));
        });
        mainLayout->addLayout(formLayout);

        // One line that never resizes the dialog: a wrapped message grew a second line after each
        // calibration and squeezed the rows above it
        m_statusLabel = new QLabel(this);
        m_statusLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        mainLayout->addWidget(m_statusLabel);

        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Apply | QDialogButtonBox::Close, this);
        connect(buttons->button(QDialogButtonBox::Apply), &QPushButton::clicked,
                this, &CameraScaleDialog::applyScale);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
        mainLayout->addWidget(buttons);

        connect(m_cameraCombo, &QComboBox::currentTextChanged,
                this, [this]() { loadSelectedCamera(); });
        loadSelectedCamera();
        // The two buttons line up in one column
        const int buttonWidth = std::max(m_removeButton->sizeHint().width(), m_calibrateButton->sizeHint().width());
        m_removeButton->setFixedWidth(buttonWidth);
        m_calibrateButton->setFixedWidth(buttonWidth);
        setMinimumWidth(sizeHint().width() + 120);
    }

    // Load the scale of the selected camera, and its preset or the groups a new preset can hold for
    void CameraScaleDialog::loadSelectedCamera()
    {
        const QString cameraId = m_cameraCombo->currentText().trimmed();
        m_pixelSizeSpinBox->setEnabled(!cameraId.isEmpty());
        m_pixelSizeSpinBox->setValue(cameraId.isEmpty() ? 0.0 : m_core->cameraPixelSizeUm(cameraId));
        const QString preset = cameraId.isEmpty() ? QString{} : m_core->cameraPixelSizePreset(cameraId);
        m_presetEdit->setText(preset);
        m_removeButton->setEnabled(!preset.isEmpty());
        // The row stays and only greys out: a row that came and went resized the dialog after each
        // calibration
        m_groupCombo->setEnabled(preset.isEmpty());
        {
            const QSignalBlocker blocker(m_groupCombo);
            m_groupCombo->clear();
            if (!preset.isEmpty())
            {
                m_groupCombo->addItem(tr("Settings of the preset"));
                return;
            }
            m_groupCombo->addItem(tr("This camera"), QString{});
            for (const QString& group : m_core->availableConfigGroups())
            {
                const QString current = m_core->currentConfig(group);
                if (!current.isEmpty())
                {
                    m_groupCombo->addItem(tr("%1 %2").arg(group, current), group);
                }
            }
        }
        updateDefaultName();
    }

    void CameraScaleDialog::updateDefaultName()
    {
        const QString group = m_groupCombo->currentData().toString();
        m_presetEdit->setPlaceholderText(group.isEmpty() ? m_cameraCombo->currentText().trimmed()
                                                         : m_core->currentConfig(group));
    }

    // Runs calibrate_stage on the selected camera, or cancels it while it runs
    void CameraScaleDialog::calibrate()
    {
        if (m_calibrateButton->text() == tr("Cancel"))
        {
            m_core->cancelOperation();
            return;
        }
        // The operation rejects an empty group, so a preset for the camera alone goes without one
        QJsonObject parameters{{QStringLiteral("cameraId"), m_cameraCombo->currentText().trimmed()}};
        const QString group = m_groupCombo->currentData().toString();
        if (!group.isEmpty())
        {
            parameters.insert(QStringLiteral("group"), group);
        }
        if (!m_presetEdit->text().trimmed().isEmpty())
        {
            parameters.insert(QStringLiteral("preset"), m_presetEdit->text().trimmed());
        }
        QString error;
        if (!m_core->startOperation(QStringLiteral("calibrate_stage"), parameters, &error))
        {
            m_statusLabel->setText(error);
            m_statusLabel->setToolTip(error);
            return;
        }
        m_calibrateButton->setText(tr("Cancel"));
        m_statusLabel->setText(tr("Calibrating, the XY stage moves"));
    }

    // Writes the scale into the pixel size preset of the configuration file
    void CameraScaleDialog::applyScale()
    {
        const QString cameraId = m_cameraCombo->currentText().trimmed();
        const double pixelSizeUm = m_pixelSizeSpinBox->value();
        QString error;
        if (!m_core->setCameraPixelSize(cameraId, pixelSizeUm, std::nullopt, m_groupCombo->currentData().toString(),
                                        m_presetEdit->text().trimmed(), &error))
        {
            m_statusLabel->setText(error);
            m_statusLabel->setToolTip(error);
            return;
        }
        loadSelectedCamera();
        m_statusLabel->setText(pixelSizeUm > 0.0 ? tr("Saved in preset %1").arg(m_presetEdit->text())
                                                 : tr("Preset removed"));
    }
}

namespace scopeone::ui
{
    SCOPEONE_REGISTER_TOOL(
        {QStringLiteral("scopeone.scale"), QString::fromUtf8(QT_TRANSLATE_NOOP("Tools", "&Scale...")), {},
         ToolWindowMode::Modal, true},
        [](ToolContext& context, QWidget* parent)
        {
            return new CameraScaleDialog(&context.core(), parent);
        })
}
