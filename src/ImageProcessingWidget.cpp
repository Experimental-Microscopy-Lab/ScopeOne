#include "ImageProcessingWidget.h"

#include "scopeone/ImageWorkspace.h"

#include "scopeone/ScopeOneCore.h"
#include "scopeone/ImageSceneModel.h"

#include <QAbstractSpinBox>
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QDoubleSpinBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QInputDialog>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMenu>
#include <QToolButton>
#include <QFrame>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineF>
#include <QLineEdit>
#include <QListWidget>
#include <QListWidgetItem>
#include <QMessageBox>
#include <QPalette>
#include <QPainter>
#include <QPushButton>
#include <QProgressBar>
#include <QRadioButton>
#include <QScrollArea>
#include <QSettings>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QSpinBox>
#include <QStyledItemDelegate>
#include <QStackedWidget>
#include <QVBoxLayout>
#include <QMouseEvent>
#include <QDebug>

#include <cmath>
#include <functional>

namespace scopeone::ui
{
    namespace
    {
        using ProcessingModuleDescriptor = scopeone::core::ProcessingModuleDescriptor;
        using ProcessingModuleInfo = scopeone::core::ScopeOneCore::ProcessingModuleInfo;
        using ProcessingParameterDescriptor = scopeone::core::ProcessingParameterDescriptor;
        using ProcessingParameterType = scopeone::core::ProcessingParameterType;

        constexpr int kProviderRole = Qt::UserRole + 1;

        // Shows a step's name on the left and its library dimmed on the right, so the names line up
        // and the libraries form a column of their own
        class ModuleTypeDelegate final : public QStyledItemDelegate
        {
        public:
            using QStyledItemDelegate::QStyledItemDelegate;

            void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
            {
                QStyledItemDelegate::paint(painter, option, index);
                QStyleOptionViewItem item(option);
                initStyleOption(&item, index);
                const QRect textRect = item.widget->style()->subElementRect(QStyle::SE_ItemViewItemText, &item, item.widget);
                painter->save();
                painter->setPen(item.palette.color((item.state & QStyle::State_Selected) ? QPalette::HighlightedText
                                                                                          : QPalette::PlaceholderText));
                painter->drawText(textRect.adjusted(0, 0, -6, 0), Qt::AlignRight | Qt::AlignVCenter,
                                  index.data(kProviderRole).toString());
                painter->restore();
            }

            QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override
            {
                QSize size = QStyledItemDelegate::sizeHint(option, index);
                size.rwidth() += option.fontMetrics.horizontalAdvance(index.data(kProviderRole).toString()) + 24;
                return size;
            }
        };

        // Size a push button to its text instead of the style's minimum button width
        void fitButtonToText(QPushButton* button)
        {
            button->setFixedWidth(button->fontMetrics().horizontalAdvance(button->text()) + 20);
        }

        // Lets the combo boxes be as narrow as the panel is, whatever their longest entry is
        void narrowCombos(QWidget* root)
        {
            for (QComboBox* combo : root->findChildren<QComboBox*>())
            {
                combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
                combo->setMinimumContentsLength(10);
                combo->setSizePolicy(QSizePolicy::Ignored, combo->sizePolicy().verticalPolicy());
            }
        }

        // The saved pipelines by name, which live in the application settings
        QJsonObject loadPresets(const QSettings& settings)
        {
            return QJsonDocument::fromJson(settings.value(QStringLiteral("ProcessingPresets")).toByteArray()).object();
        }

        void storePresets(QSettings& settings, const QJsonObject& presets)
        {
            settings.setValue(QStringLiteral("ProcessingPresets"), QJsonDocument(presets).toJson(QJsonDocument::Compact));
        }

        class MaskPreviewWidget final : public QWidget
        {
        public:
            explicit MaskPreviewWidget(QWidget* parent)
                : QWidget(parent)
            {
                setMinimumSize(220, 220);
                setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
                setMouseTracking(true);
            }

            void setParameters(const QVariantMap& parameters)
            {
                m_parameters = parameters;
                update();
            }

            void setParametersChanged(std::function<void(const QVariantMap&)> callback)
            {
                m_parametersChanged = std::move(callback);
            }

        protected:
            void paintEvent(QPaintEvent*) override
            {
                QPainter painter(this);
                const QColor background = palette().color(QPalette::Base);
                painter.fillRect(rect(), background);
                painter.setRenderHint(QPainter::Antialiasing);
                const QRectF area = plotArea();
                painter.setPen(palette().color(QPalette::Mid));
                painter.drawLine(area.center().x(), area.top(), area.center().x(), area.bottom());
                painter.drawLine(area.left(), area.center().y(), area.right(), area.center().y());

                const QPointF center = centerPoint();
                const double sizeX = m_parameters.value(QStringLiteral("size_x"), 0.1).toDouble() * area.width();
                const double sizeY = m_parameters.value(QStringLiteral("size_y"), 0.1).toDouble() * area.height();
                const double rotation = m_parameters.value(QStringLiteral("rotation")).toDouble();
                const int shape = m_parameters.value(QStringLiteral("shape")).toInt();
                painter.save();
                painter.translate(center);
                painter.rotate(-rotation);
                painter.setPen(QPen(QColor(90, 210, 255), 2));
                painter.setBrush(QColor(90, 210, 255, 70));
                if (shape == 1)
                {
                    painter.drawRect(QRectF(-sizeX / 2.0, -sizeY / 2.0, sizeX, sizeY));
                }
                else
                {
                    painter.drawEllipse(QRectF(-sizeX / 2.0, -sizeY / 2.0, sizeX, sizeY));
                    if (shape == 2)
                    {
                        const double inner = m_parameters.value(QStringLiteral("inner_size")).toDouble()
                                              * area.width();
                        painter.setBrush(background);
                        painter.drawEllipse(QRectF(-inner / 2.0, -inner / 2.0, inner, inner));
                    }
                }
                painter.restore();

                painter.setPen(Qt::NoPen);
                painter.setBrush(QColor(255, 120, 90));
                painter.drawEllipse(center, 4, 4);
                painter.setBrush(QColor(90, 210, 255));
                painter.drawEllipse(handlePoint(), 5, 5);
            }

            void mousePressEvent(QMouseEvent* event) override
            {
                if (QLineF(event->position(), centerPoint()).length() < 14.0)
                {
                    m_dragMode = DragMode::Move;
                }
                else if (QLineF(event->position(), handlePoint()).length() < 14.0)
                {
                    m_dragMode = DragMode::Resize;
                }
                else
                {
                    m_dragMode = DragMode::None;
                }
                m_lastPosition = event->position();
            }

            void mouseMoveEvent(QMouseEvent* event) override
            {
                if (m_dragMode == DragMode::None)
                {
                    return;
                }
                QVariantMap parameters = m_parameters;
                if (m_dragMode == DragMode::Move)
                {
                    const QPointF delta = event->position() - m_lastPosition;
                    parameters[QStringLiteral("center_x")] = qBound(-0.5,
                                                                    parameters.value(QStringLiteral("center_x")).toDouble()
                                                                        + delta.x() / plotArea().width(),
                                                                    0.5);
                    parameters[QStringLiteral("center_y")] = qBound(-0.5,
                                                                    parameters.value(QStringLiteral("center_y")).toDouble()
                                                                        + delta.y() / plotArea().height(),
                                                                    0.5);
                }
                else
                {
                    const QPointF center = centerPoint();
                    parameters[QStringLiteral("size_x")] = qBound(0.001,
                                                                  2.0 * std::abs(event->position().x() - center.x())
                                                                      / plotArea().width(),
                                                                  1.0);
                    parameters[QStringLiteral("size_y")] = qBound(0.001,
                                                                  2.0 * std::abs(event->position().y() - center.y())
                                                                      / plotArea().height(),
                                                                  1.0);
                }
                m_lastPosition = event->position();
                if (m_parametersChanged)
                {
                    m_parametersChanged(parameters);
                }
            }

            void mouseReleaseEvent(QMouseEvent*) override
            {
                m_dragMode = DragMode::None;
            }

        private:
            enum class DragMode
            {
                None,
                Move,
                Resize
            };

            // The center of the shape and the handle on its right edge that sets its size
            QPointF centerPoint() const
            {
                return toWidget(m_parameters.value(QStringLiteral("center_x")).toDouble(),
                                m_parameters.value(QStringLiteral("center_y")).toDouble());
            }

            QPointF handlePoint() const
            {
                return toWidget(m_parameters.value(QStringLiteral("center_x")).toDouble()
                                    + m_parameters.value(QStringLiteral("size_x"), 0.1).toDouble() / 2.0,
                                m_parameters.value(QStringLiteral("center_y")).toDouble());
            }

            QPointF toWidget(double x, double y) const
            {
                const QRectF area = plotArea();
                return {area.left() + (x + 0.5) * area.width(),
                        area.top() + (y + 0.5) * area.height()};
            }

            QRectF plotArea() const
            {
                const qreal side = qMin(width(), height());
                return QRectF((width() - side) / 2.0,
                              (height() - side) / 2.0,
                              side,
                              side);
            }

            QVariantMap m_parameters;
            std::function<void(const QVariantMap&)> m_parametersChanged;
            QPointF m_lastPosition;
            DragMode m_dragMode{DragMode::None};
        };

        void configureSpinBox(QAbstractSpinBox* spinBox)
        {
            spinBox->setKeyboardTracking(false);
            spinBox->setCorrectionMode(QAbstractSpinBox::CorrectToNearestValue);
        }

        class FilePathEditor final : public QWidget
        {
        public:
            FilePathEditor(const QString& path,
                           const QString& fileFilter,
                           std::function<void()> changed,
                           QWidget* parent)
                : QWidget(parent), m_fileFilter(fileFilter), m_changed(std::move(changed))
            {
                auto* layout = new QHBoxLayout(this);
                layout->setContentsMargins(0, 0, 0, 0);
                m_pathEdit = new QLineEdit(path, this);
                auto* browseButton = new QPushButton(tr("Browse"), this);
                setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
                setMaximumWidth(300);
                fitButtonToText(browseButton);
                layout->addWidget(m_pathEdit, 1);
                layout->addWidget(browseButton);
                // editingFinished also fires on focus out with the text unchanged
                connect(m_pathEdit, &QLineEdit::editingFinished, this, [this]()
                {
                    if (!m_pathEdit->isModified()) return;
                    m_pathEdit->setModified(false);
                    m_changed();
                });
                connect(browseButton, &QPushButton::clicked, this, [this]()
                {
                    QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
                    const QString initialPath = m_pathEdit->text().isEmpty()
                        ? settings.value(QStringLiteral("LastOnnxDirectory"), QDir::homePath()).toString()
                        : m_pathEdit->text();
                    const QString path = QFileDialog::getOpenFileName(
                        this, tr("Select File"), initialPath, m_fileFilter);
                    if (!path.isEmpty())
                    {
                        settings.setValue(QStringLiteral("LastOnnxDirectory"),
                                          QFileInfo(path).absolutePath());
                        m_pathEdit->setText(path);
                        m_changed();
                    }
                });
            }

            QString path() const
            {
                return m_pathEdit->text();
            }

            void setPath(const QString& path)
            {
                m_pathEdit->setText(path);
            }

        private:
            QLineEdit* m_pathEdit;
            QString m_fileFilter;
            std::function<void()> m_changed;
        };

        class ModuleConfigWidget final : public QWidget
        {
        public:
            ModuleConfigWidget(scopeone::core::ScopeOneCore* core,
                               int moduleIndex,
                               const ProcessingModuleInfo& info,
                               const QString& cameraId,
                               QWidget* parent)
                : QWidget(parent), m_core(core), m_moduleIndex(moduleIndex), m_cameraId(cameraId)
            {
                auto* layout = new QVBoxLayout(this);
                auto* group = new QGroupBox(info.name(), this);
                auto* form = new QFormLayout(group);
                if (info.descriptor().id == QStringLiteral("scopeone.mask"))
                {
                    auto* preview = new MaskPreviewWidget(group);
                    preview->setParameters(info.parameters());
                    preview->setParametersChanged([this, preview](const QVariantMap& parameters)
                    {
                        preview->setParameters(parameters);
                        m_core->setProcessingModuleParameters(m_moduleIndex, parameters, m_cameraId);
                    });
                    form->addRow(preview);
                    m_maskPreview = preview;
                }
                for (const ProcessingParameterDescriptor& parameter : info.descriptor().parameters)
                {
                    QWidget* editor = createEditor(parameter,
                                                   info.parameters().value(parameter.key,
                                                                           parameter.defaultValue),
                                                   group);
                    m_editors.insert(parameter.key, editor);
                    m_descriptors.insert(parameter.key, parameter);
                    form->addRow(parameter.name + QLatin1Char(':'), editor);
                }
                m_form = form;
                updateShownRows();
                layout->addWidget(group);

                if (info.descriptor().resettable)
                {
                    auto* resetButton = new QPushButton(tr("Reset State"), this);
                    connect(resetButton, &QPushButton::clicked, this, [this]()
                    {
                        m_core->resetProcessingModuleState(m_moduleIndex, m_cameraId);
                    });
                    layout->addWidget(resetButton);
                }
                layout->addStretch();
            }

            void setParameters(const QVariantMap& parameters)
            {
                for (auto it = m_descriptors.constBegin(); it != m_descriptors.constEnd(); ++it)
                {
                    QWidget* editor = m_editors.value(it.key());
                    const QVariant value = parameters.value(it.key(), it->defaultValue);
                    const QSignalBlocker blocker(editor);
                    switch (it->type)
                    {
                    case ProcessingParameterType::Integer:
                        qobject_cast<QSpinBox*>(editor)->setValue(value.toInt());
                        break;
                    case ProcessingParameterType::Real:
                        qobject_cast<QDoubleSpinBox*>(editor)->setValue(value.toDouble());
                        break;
                    case ProcessingParameterType::Boolean:
                        qobject_cast<QCheckBox*>(editor)->setChecked(value.toBool());
                        break;
                    case ProcessingParameterType::Choice:
                    {
                        auto* combo = qobject_cast<QComboBox*>(editor);
                        combo->setCurrentIndex(combo->findData(value));
                        break;
                    }
                    case ProcessingParameterType::FilePath:
                        static_cast<FilePathEditor*>(editor)->setPath(value.toString());
                        break;
                    }
                }
                if (m_maskPreview)
                {
                    m_maskPreview->setParameters(parameters);
                }
                updateShownRows();
            }

        private:
            // Shows only the parameters that the current choices use
            void updateShownRows()
            {
                for (auto it = m_descriptors.constBegin(); it != m_descriptors.constEnd(); ++it)
                {
                    // Hiding the only choice also prevented switching an unavailable GPU back to CPU.
                    const bool singleChoice = it->type == ProcessingParameterType::Choice
                        && it->choices.size() == 1 && editorValue(it.key()).isValid();
                    const bool applicable = it->shownWithKey.isEmpty()
                        || it->shownWithValues.contains(editorValue(it->shownWithKey).toInt());
                    const bool onCpu = !it->cpuOnly || editorValue(QStringLiteral("device")) == QVariant(0);
                    m_form->setRowVisible(m_editors.value(it.key()), !singleChoice && applicable && onCpu);
                }
            }

            QWidget* createEditor(const ProcessingParameterDescriptor& descriptor,
                                  const QVariant& value,
                                  QWidget* parent)
            {
                switch (descriptor.type)
                {
                case ProcessingParameterType::Integer:
                {
                    auto* editor = new QSpinBox(parent);
                    editor->setRange(descriptor.minimum.toInt(), descriptor.maximum.toInt());
                    editor->setSingleStep(qMax(1, descriptor.step.toInt()));
                    editor->setValue(value.toInt());
                    configureSpinBox(editor);
                    connect(editor, QOverload<int>::of(&QSpinBox::valueChanged),
                            this, [this]() { apply(); });
                    return editor;
                }
                case ProcessingParameterType::Real:
                {
                    auto* editor = new QDoubleSpinBox(parent);
                    editor->setRange(descriptor.minimum.toDouble(), descriptor.maximum.toDouble());
                    editor->setSingleStep(descriptor.step.toDouble());
                    editor->setDecimals(descriptor.decimals);
                    editor->setValue(value.toDouble());
                    configureSpinBox(editor);
                    connect(editor, QOverload<double>::of(&QDoubleSpinBox::valueChanged),
                            this, [this]() { apply(); });
                    return editor;
                }
                case ProcessingParameterType::Boolean:
                {
                    auto* editor = new QCheckBox(parent);
                    editor->setChecked(value.toBool());
                    connect(editor, &QCheckBox::toggled, this, [this]() { apply(); });
                    return editor;
                }
                case ProcessingParameterType::Choice:
                {
                    auto* editor = new QComboBox(parent);
                    for (const auto& choice : descriptor.choices)
                    {
                        editor->addItem(choice.name, choice.value);
                    }
                    editor->setCurrentIndex(editor->findData(value));
                    connect(editor, QOverload<int>::of(&QComboBox::currentIndexChanged),
                            this, [this]() { apply(); });
                    return editor;
                }
                case ProcessingParameterType::FilePath:
                    return new FilePathEditor(value.toString(),
                                              descriptor.fileFilter,
                                              [this]() { apply(); },
                                              parent);
                }
                return new QWidget(parent);
            }

            QVariant editorValue(const QString& key) const
            {
                QWidget* editor = m_editors.value(key);
                switch (m_descriptors.value(key).type)
                {
                case ProcessingParameterType::Integer:
                    return qobject_cast<QSpinBox*>(editor)->value();
                case ProcessingParameterType::Real:
                    return qobject_cast<QDoubleSpinBox*>(editor)->value();
                case ProcessingParameterType::Boolean:
                    return qobject_cast<QCheckBox*>(editor)->isChecked();
                case ProcessingParameterType::Choice:
                    return qobject_cast<QComboBox*>(editor)->currentData();
                case ProcessingParameterType::FilePath:
                    return static_cast<FilePathEditor*>(editor)->path();
                }
                return {};
            }

            void apply()
            {
                QVariantMap parameters;
                for (auto it = m_descriptors.constBegin(); it != m_descriptors.constEnd(); ++it)
                {
                    const QVariant value = editorValue(it.key());
                    if (value.isValid())
                    {
                        parameters.insert(it.key(), value);
                    }
                }
                m_core->setProcessingModuleParameters(m_moduleIndex, parameters, m_cameraId);
                updateShownRows();
            }

            scopeone::core::ScopeOneCore* m_core;
            int m_moduleIndex;
            QString m_cameraId;
            QHash<QString, QWidget*> m_editors;
            QHash<QString, ProcessingParameterDescriptor> m_descriptors;
            MaskPreviewWidget* m_maskPreview{nullptr};
            QFormLayout* m_form{nullptr};
        };
    }

    ImageProcessingWidget::ImageProcessingWidget(scopeone::core::ScopeOneCore* core,
                                                 QWidget* parent)
        : QWidget(parent), m_scopeonecore(core), m_workspace(core->imageWorkspace())
    {
        setAutoFillBackground(true);
        setBackgroundRole(QPalette::Window);
        m_processingRunning = core->isRealTimeProcessingEnabled();
        setupUI();
        narrowCombos(this);
        refreshTargets();

        connect(core, &scopeone::core::ScopeOneCore::availableProcessingModulesChanged,
                this, &ImageProcessingWidget::fillModuleTypes);
        connect(core, &scopeone::core::ScopeOneCore::processingModulesChanged,
                this, [this]()
                {
                    refreshTargets();
                    updateModuleList();
                    updateConfigWidget();
                    updateRunButtons();
                });
        connect(core, &scopeone::core::ScopeOneCore::processingModuleParametersChanged,
                this, [this](int moduleIndex)
                {
                    if (moduleIndex == m_moduleList->currentRow()
                        && m_configStack->currentWidget() != m_emptyConfigWidget)
                    {
                        const auto modules = m_scopeonecore->processingModules(m_targetCamera);
                        if (moduleIndex >= 0 && moduleIndex < modules.size())
                        {
                            static_cast<ModuleConfigWidget*>(m_configStack->currentWidget())
                                ->setParameters(modules.at(moduleIndex).parameters());
                        }
                    }
                });
        connect(core, &scopeone::core::ScopeOneCore::processingSettingsChanged,
                this, [this]()
                {
                    updateProcessingSettings();
                    updateRunButtons();
                    syncProcessingState();
                });
        connect(core, &scopeone::core::ScopeOneCore::hardwareDevicesChanged,
                this, &ImageProcessingWidget::refreshSources);
        connect(core, &scopeone::core::ScopeOneCore::recordingSessionsChanged,
                this, &ImageProcessingWidget::refreshSources);
        connect(core->imageSceneModel(), &scopeone::core::ImageSceneModel::layersChanged,
                this, &ImageProcessingWidget::refreshSources);
        connect(core, &scopeone::core::ScopeOneCore::imageProcessingFinished,
                this, [this](quint64 requestId,
                             const QString& inputSourceId,
                             const scopeone::core::ImageFrame& frame,
                             const QString& error)
                {
                    if (!finishDirectProcessing(requestId, error, frame.isValid()))
                    {
                        return;
                    }
                    const QString outputSourceId = QStringLiteral("processed:%1")
                                                       .arg(scopeone::core::ScopeOneCore::sourceIdFromLayerKey(
                                                           inputSourceId));
                    const auto output = m_scopeonecore->publishStaticFrame(
                        outputSourceId, frame, tr("Processed Image"));
                    if (output.isValid())
                    {
                        emit processedLayerReady(
                            scopeone::core::ScopeOneCore::staticLayerKey(outputSourceId));
                    }
                });
        connect(core, &scopeone::core::ScopeOneCore::stackProcessingProgress,
                this, [this](quint64 requestId, qint64 completed, qint64 total)
                {
                    if (requestId == m_offlineProcessingRequestId)
                    {
                        m_processingProgress->setMaximum(static_cast<int>(total));
                        m_processingProgress->setValue(static_cast<int>(completed));
                    }
                });
        connect(core, &scopeone::core::ScopeOneCore::stackProcessingFinished,
                this, [this](quint64 requestId,
                             const std::shared_ptr<scopeone::core::ScopeOneCore::RecordingSessionData>& session,
                             const QString& error)
                {
                    if (!finishDirectProcessing(requestId, error, session != nullptr))
                    {
                        return;
                    }
                    emit processedStackReady(session);
                    refreshSources();
                });
        connect(core, &scopeone::core::ScopeOneCore::layerStackProcessingFinished,
                this, [this](quint64 requestId,
                             const QString& outputLayerKey,
                             const QString& error)
                {
                    if (!finishDirectProcessing(requestId, error, !outputLayerKey.isEmpty()))
                    {
                        return;
                    }
                    emit processedLayerReady(outputLayerKey);
                    refreshSources();
                });
        connect(m_workspace, &scopeone::core::ImageWorkspace::activeDocumentChanged,
                this, [this]()
                {
                    refreshSources();
                    const int index = m_sourceCombo->findData(
                        m_workspace->activeDocumentId(), Qt::UserRole + 1);
                    if (index >= 0)
                    {
                        m_sourceCombo->setCurrentIndex(index);
                    }
                });
        connect(m_workspace, &scopeone::core::ImageWorkspace::documentsChanged,
                this, &ImageProcessingWidget::refreshSources);
        connect(m_workspace, &scopeone::core::ImageWorkspace::documentProcessingProgress,
                this, [this](quint64 requestId, qint64 completed, qint64 total)
                {
                    if (!m_directProcessingRequest
                        && requestId == m_offlineProcessingRequestId)
                    {
                        m_processingProgress->setMaximum(static_cast<int>(total));
                        m_processingProgress->setValue(static_cast<int>(completed));
                    }
                });
        connect(m_workspace, &scopeone::core::ImageWorkspace::documentProcessingFinished,
                this, [this](quint64 requestId, const QString&, const QString& error)
                {
                    if (m_directProcessingRequest
                        || requestId != m_offlineProcessingRequestId)
                    {
                        return;
                    }
                    finishOfflineProcessing();
                    if (!error.isEmpty())
                    {
                        emit problem(tr("Processing Failed"), error);
                    }
                });

        updateProcessingSettings();
        refreshSources();
        updateModuleList();
        updateConfigWidget();
        updateRunButtons();
    }

    void ImageProcessingWidget::setupUI()
    {
        auto* mainLayout = new QVBoxLayout(this);
        mainLayout->setContentsMargins(0, 0, 0, 0);
        auto* scrollArea = new QScrollArea(this);
        scrollArea->setWidgetResizable(true);
        scrollArea->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        scrollArea->setVerticalScrollBarPolicy(Qt::ScrollBarAsNeeded);
        scrollArea->setFrameShape(QFrame::NoFrame);

        auto* content = new QWidget(scrollArea);
        content->setAutoFillBackground(true);
        content->setBackgroundRole(QPalette::Window);
        auto* contentLayout = new QVBoxLayout(content);
        contentLayout->setContentsMargins(5, 5, 5, 5);
        QWidget* pipelineGroup = setupModuleList();
        QWidget* parametersGroup = setupModuleConfig();
        QWidget* executionGroup = setupExecutionControls();
        QWidget* inputGroup = setupInputControls();
        contentLayout->addWidget(inputGroup);
        contentLayout->addWidget(pipelineGroup);
        contentLayout->addWidget(parametersGroup, 1);
        scrollArea->setWidget(content);
        mainLayout->addWidget(scrollArea, 1);
        // The controls that run the steps stay in view below the scrolling part
        mainLayout->addWidget(executionGroup);
        mainLayout->setContentsMargins(5, 0, 5, 5);
    }

    QWidget* ImageProcessingWidget::setupInputControls()
    {
        auto* inputControlsGroup = new QGroupBox(tr("Pipeline Input"), this);
        auto* layout = new QGridLayout(inputControlsGroup);
        m_liveModeRadio = new QRadioButton(tr("Live Stream"), inputControlsGroup);
        m_staticModeRadio = new QRadioButton(tr("Image / Stack"), inputControlsGroup);
        m_liveModeRadio->setChecked(true);
        layout->addWidget(m_liveModeRadio, 0, 0);
        layout->addWidget(m_staticModeRadio, 0, 1);
        m_sourceLabel = new QLabel(inputControlsGroup);
        layout->addWidget(m_sourceLabel, 1, 0);
        m_liveSourceCombo = new QComboBox(inputControlsGroup);
        m_liveSourceCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        layout->addWidget(m_liveSourceCombo, 1, 1, 1, 2);
        m_sourceCombo = new QComboBox(inputControlsGroup);
        m_sourceCombo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
        layout->addWidget(m_sourceCombo, 1, 1, 1, 2);
        m_rangeLabel = new QLabel(tr("Range"), inputControlsGroup);
        layout->addWidget(m_rangeLabel, 2, 0);
        m_offlineScopeCombo = new QComboBox(inputControlsGroup);
        m_offlineScopeCombo->addItem(tr("Current frame"), false);
        m_offlineScopeCombo->addItem(tr("Entire stack"), true);
        layout->addWidget(m_offlineScopeCombo, 2, 1, 1, 2);
        layout->setColumnStretch(2, 1);
        connect(m_liveModeRadio, &QRadioButton::toggled,
                this, &ImageProcessingWidget::onInputModeChanged);
        connect(m_staticModeRadio, &QRadioButton::toggled,
                this, &ImageProcessingWidget::onInputModeChanged);
        connect(m_liveSourceCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
                this, [this]()
                {
                    const QString sourceCamera = m_liveSourceCombo->currentData().toString();
                    m_scopeonecore->setRealTimeProcessingSource(sourceCamera);
                    // Keep the pipeline editor aligned with the chosen live camera target
                    if (m_targetCombo && m_targetCamera != sourceCamera)
                    {
                        m_targetCamera = sourceCamera;
                        refreshTargets();
                        updateModuleList();
                        updateConfigWidget();
                    }
                    updateRunButtons();
                });
        connect(m_sourceCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
                this, [this]() { updateRunButtons(); });
        connect(m_offlineScopeCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
                this, [this]() { updateRunButtons(); });
        onInputModeChanged();
        return inputControlsGroup;
    }

    QWidget* ImageProcessingWidget::setupExecutionControls()
    {
        auto* executionControlsGroup = new QGroupBox(tr("Pipeline Output & Execution"), this);
        auto* layout = new QGridLayout(executionControlsGroup);
        layout->addWidget(new QLabel(tr("Bit depth"), executionControlsGroup), 0, 0);
        m_processingBitDepthCombo = new QComboBox(executionControlsGroup);
        m_processingBitDepthCombo->addItem(
            tr("8-bit"), static_cast<int>(scopeone::core::ProcessingBitDepth::Bit8));
        m_processingBitDepthCombo->addItem(
            tr("16-bit"), static_cast<int>(scopeone::core::ProcessingBitDepth::Bit16));
        connect(m_processingBitDepthCombo, QOverload<int>::of(&QComboBox::currentIndexChanged),
                this, &ImageProcessingWidget::onProcessingBitDepthChanged);
        layout->addWidget(m_processingBitDepthCombo, 0, 1);
        m_executeButton = new QPushButton(executionControlsGroup);
        m_cancelProcessingButton = new QPushButton(tr("Cancel"), executionControlsGroup);
        m_cancelProcessingButton->setEnabled(false);
        connect(m_executeButton, &QPushButton::clicked,
                this, [this]()
                {
                    if (m_liveModeRadio->isChecked())
                    {
                        onLiveProcessingToggled(!m_scopeonecore->isRealTimeProcessingEnabled());
                    }
                    else
                    {
                        onRunOfflineProcessing();
                    }
                });
        connect(m_cancelProcessingButton, &QPushButton::clicked,
                this, &ImageProcessingWidget::onCancelProcessing);
        layout->addWidget(m_executeButton, 1, 0, 1, 2);
        layout->addWidget(m_cancelProcessingButton, 1, 2);
        m_processingProgress = new QProgressBar(executionControlsGroup);
        m_processingProgress->setVisible(false);
        layout->addWidget(m_processingProgress, 2, 0, 1, 3);
        return executionControlsGroup;
    }

    void ImageProcessingWidget::onInputModeChanged()
    {
        const bool liveMode = m_liveModeRadio->isChecked();
        m_sourceLabel->setText(liveMode ? tr("Target") : tr("Source"));
        m_liveSourceCombo->setVisible(liveMode);
        m_sourceCombo->setVisible(!liveMode);
        m_rangeLabel->setVisible(!liveMode);
        m_offlineScopeCombo->setVisible(!liveMode);
        updateRunButtons();
    }

    QWidget* ImageProcessingWidget::setupModuleList()
    {
        auto* group = new QGroupBox(tr("Pipeline"), this);
        auto* layout = new QVBoxLayout(group);
        layout->setSpacing(6);

        // Multi-camera target selector (hidden when single camera)
        m_targetRowWidget = new QWidget(group);
        auto* targetRow = new QHBoxLayout(m_targetRowWidget);
        targetRow->setContentsMargins(0, 0, 0, 0);
        targetRow->setSpacing(6);
        targetRow->addWidget(new QLabel(tr("Pipeline:"), m_targetRowWidget));
        m_targetCombo = new QComboBox(m_targetRowWidget);
        targetRow->addWidget(m_targetCombo, 1);
        layout->addWidget(m_targetRowWidget);

        m_customPipelineCheck = new QCheckBox(group);
        connect(m_customPipelineCheck, &QCheckBox::toggled,
                this, &ImageProcessingWidget::onCustomPipelineToggled);
        layout->addWidget(m_customPipelineCheck);

        m_targetInfo = new QLabel(group);
        m_targetInfo->setWordWrap(true);
        layout->addWidget(m_targetInfo);

        connect(m_targetCombo, qOverload<int>(&QComboBox::currentIndexChanged), this,
                [this](int) { onTargetChanged(); });

        m_addModuleButton = new QPushButton(tr("+ Add"), group);
        m_moveModuleUpButton = new QPushButton(tr("Up"), group);
        m_moveModuleDownButton = new QPushButton(tr("Down"), group);
        m_removeModuleButton = new QPushButton(tr("Remove"), group);
        m_presetButton = new QToolButton(group);
        m_presetButton->setText(tr("Presets"));
        m_presetButton->setPopupMode(QToolButton::InstantPopup);
        m_presetMenu = new QMenu(m_presetButton);
        m_presetButton->setMenu(m_presetMenu);
        connect(m_presetMenu, &QMenu::aboutToShow, this, &ImageProcessingWidget::fillPresetMenu);

        m_pythonButton = new QToolButton(group);
        m_pythonButton->setText(tr("Python"));
        m_pythonButton->setPopupMode(QToolButton::InstantPopup);
        m_pythonMenu = new QMenu(m_pythonButton);
        m_pythonButton->setMenu(m_pythonMenu);
        connect(m_pythonMenu, &QMenu::aboutToShow, this, &ImageProcessingWidget::fillPythonMenu);

        int buttonWidth = 0;
        for (QPushButton* button : {m_addModuleButton, m_moveModuleUpButton, m_moveModuleDownButton, m_removeModuleButton})
        {
            buttonWidth = (std::max)(buttonWidth, button->fontMetrics().horizontalAdvance(button->text()) + 20);
        }
        buttonWidth = (std::max)(buttonWidth, m_presetButton->sizeHint().width());
        buttonWidth = (std::max)(buttonWidth, m_pythonButton->sizeHint().width());
        for (QPushButton* button : {m_addModuleButton, m_moveModuleUpButton, m_moveModuleDownButton, m_removeModuleButton})
        {
            button->setFixedWidth(buttonWidth);
        }
        m_presetButton->setFixedWidth(buttonWidth);
        m_pythonButton->setFixedWidth(buttonWidth);

        // Unified search + Add row aligned with the right-hand button column
        auto* addRow = new QHBoxLayout;
        addRow->setSpacing(6);
        m_moduleTypeCombo = new QComboBox(group);
        fillModuleTypes();
        m_moduleTypeCombo->setEditable(true);
        m_moduleTypeCombo->setInsertPolicy(QComboBox::NoInsert);
        // The default inline completer has no popup to receive the provider delegate.
        m_moduleTypeCombo->completer()->setCompletionMode(QCompleter::PopupCompletion);
        m_moduleTypeCombo->completer()->setFilterMode(Qt::MatchContains);
        m_moduleTypeCombo->completer()->setCaseSensitivity(Qt::CaseInsensitive);
        m_moduleTypeCombo->setItemDelegate(new ModuleTypeDelegate(m_moduleTypeCombo));
        m_moduleTypeCombo->completer()->popup()->setItemDelegate(new ModuleTypeDelegate(m_moduleTypeCombo));
        m_moduleTypeCombo->lineEdit()->setPlaceholderText(tr("Search or pick a step..."));
        m_moduleTypeCombo->lineEdit()->installEventFilter(this);
        m_moduleTypeCombo->completer()->popup()->installEventFilter(this);
        connect(m_addModuleButton, &QPushButton::clicked, this, &ImageProcessingWidget::onAddModuleClicked);
        addRow->addWidget(m_moduleTypeCombo, 1);
        addRow->addWidget(m_addModuleButton);
        layout->addLayout(addRow);

        // Step list on the left (with drag-and-drop) and vertical action buttons on the right
        m_moduleList = new QListWidget(group);
        m_moduleList->setDragDropMode(QAbstractItemView::InternalMove);
        m_moduleList->setDefaultDropAction(Qt::MoveAction);
        m_moduleList->setSelectionMode(QAbstractItemView::SingleSelection);
        m_moduleList->setMinimumHeight(130);
        connect(m_moduleList, &QListWidget::currentRowChanged,
                this, &ImageProcessingWidget::onModuleSelectionChanged);
        connect(m_moduleList, &QListWidget::itemChanged,
                this, &ImageProcessingWidget::onModuleItemChanged);
        connect(m_moduleList->model(), &QAbstractItemModel::rowsMoved,
                this, &ImageProcessingWidget::onModuleRowsMoved);

        connect(m_moveModuleUpButton, &QPushButton::clicked,
                this, &ImageProcessingWidget::onMoveModuleUpClicked);
        connect(m_moveModuleDownButton, &QPushButton::clicked,
                this, &ImageProcessingWidget::onMoveModuleDownClicked);
        connect(m_removeModuleButton, &QPushButton::clicked,
                this, &ImageProcessingWidget::onRemoveModuleClicked);

        auto* listRow = new QHBoxLayout;
        listRow->setSpacing(6);
        listRow->addWidget(m_moduleList, 1);
        auto* controls = new QVBoxLayout;
        controls->setSpacing(4);
        controls->addWidget(m_moveModuleUpButton);
        controls->addWidget(m_moveModuleDownButton);
        controls->addWidget(m_removeModuleButton);
        controls->addWidget(m_presetButton);
        controls->addWidget(m_pythonButton);
        controls->addStretch(1);
        listRow->addLayout(controls);
        layout->addLayout(listRow);

        m_emptyPipelineHint = new QLabel(
            tr("No steps yet. Search for a module above and click + Add, or load a preset."), group);
        m_emptyPipelineHint->setWordWrap(true);
        {
            QPalette pal = m_emptyPipelineHint->palette();
            pal.setColor(QPalette::WindowText, pal.color(QPalette::Disabled, QPalette::WindowText));
            m_emptyPipelineHint->setPalette(pal);
        }
        layout->addWidget(m_emptyPipelineHint);

        return group;
    }

    QWidget* ImageProcessingWidget::setupModuleConfig()
    {
        m_configGroup = new QGroupBox(tr("Step Parameters"), this);
        auto* group = m_configGroup;
        auto* layout = new QVBoxLayout(group);
        m_configStack = new QStackedWidget(group);
        m_emptyConfigWidget = new QWidget(m_configStack);
        auto* emptyLayout = new QVBoxLayout(m_emptyConfigWidget);
        emptyLayout->addWidget(new QLabel(tr("Select a module to configure"), m_emptyConfigWidget));
        emptyLayout->addStretch();
        m_configStack->addWidget(m_emptyConfigWidget);
        layout->addWidget(m_configStack);
        return group;
    }

    void ImageProcessingWidget::updateModuleList()
    {
        const int currentRow = m_moduleList->currentRow();
        const auto modules = m_scopeonecore->processingModules(m_targetCamera);
        const QSignalBlocker blocker(m_moduleList);
        m_moduleList->clear();
        const QColor disabledColor = m_moduleList->palette().color(QPalette::Disabled, QPalette::Text);
        for (int index = 0; index < modules.size(); ++index)
        {
            const ProcessingModuleInfo& module = modules.at(index);
            auto* item = new QListWidgetItem(
                tr("%1. %2").arg(index + 1).arg(module.name()), m_moduleList);
            item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
            item->setCheckState(module.enabled() ? Qt::Checked : Qt::Unchecked);
            if (!module.enabled())
            {
                QFont font = item->font();
                font.setItalic(true);
                item->setFont(font);
                item->setForeground(disabledColor);
            }
            item->setToolTip(module.enabled()
                                 ? tr("Enabled (drag to reorder)")
                                 : tr("Bypassed (check to enable)"));
        }
        if (m_emptyPipelineHint)
        {
            m_emptyPipelineHint->setVisible(modules.isEmpty());
        }
        if (!modules.isEmpty())
        {
            m_moduleList->setCurrentRow(qBound(0, currentRow, modules.size() - 1));
        }
        else
        {
            m_moduleList->clearSelection();
        }
    }

    void ImageProcessingWidget::updateConfigWidget()
    {
        while (m_configStack->count() > 1)
        {
            QWidget* widget = m_configStack->widget(1);
            m_configStack->removeWidget(widget);
            widget->deleteLater();
        }
        m_configStack->setCurrentWidget(m_emptyConfigWidget);
        m_configGroup->setTitle(tr("Step Parameters"));
        const int row = m_moduleList->currentRow();
        const auto modules = m_scopeonecore->processingModules(m_targetCamera);
        if (row < 0 || row >= modules.size())
        {
            return;
        }
        m_configGroup->setTitle(tr("Step Parameters: %1. %2").arg(row + 1).arg(modules.at(row).name()));
        auto* editor = new ModuleConfigWidget(m_scopeonecore, row, modules.at(row), m_targetCamera, m_configStack);
        narrowCombos(editor);
        m_configStack->addWidget(editor);
        m_configStack->setCurrentWidget(editor);
    }

    void ImageProcessingWidget::updateRunButtons()
    {
        const bool running = m_scopeonecore->isRealTimeProcessingEnabled();
        const bool idle = m_offlineProcessingRequestId == 0;
        // The steps of a camera that runs the shared ones can only be looked at
        const bool editable = !running && idle && pipelineEditable();
        m_processingBitDepthCombo->setEnabled(!running && idle);
        m_moduleList->setEnabled(editable);
        m_moduleList->setDragEnabled(editable);
        m_moduleTypeCombo->setEnabled(editable);
        m_addModuleButton->setEnabled(editable);
        m_removeModuleButton->setEnabled(editable && m_moduleList->currentRow() >= 0);
        m_moveModuleUpButton->setEnabled(editable && m_moduleList->currentRow() > 0);
        m_moveModuleDownButton->setEnabled(editable
                                           && m_moduleList->currentRow() >= 0
                                           && m_moduleList->currentRow() < m_moduleList->count() - 1);
        m_configStack->setEnabled(editable);
        m_presetButton->setEnabled(editable);
        m_targetCombo->setEnabled(!running && idle);
        m_customPipelineCheck->setEnabled(!running && idle);

        const bool liveMode = m_liveModeRadio->isChecked();
        const QString sourceType = m_sourceCombo->currentData(Qt::UserRole).toString();
        const bool hasPipeline = anyPipelineHasSteps();
        const QString sourceId = m_sourceCombo->currentData(Qt::UserRole + 1).toString();
        const bool hasSource = !sourceType.isEmpty();
        const bool sourceAvailable = hasSource
                                     && (sourceType == QStringLiteral("layer")
                                         || sourceType == QStringLiteral("stack")
                                         || m_workspace->document(sourceId).ready);
        const bool canProcessImage = sourceType == QStringLiteral("layer")
                                      || sourceType == QStringLiteral("document")
                                      || sourceType == QStringLiteral("document_stack");
        const int sliceCount = (sourceType == QStringLiteral("layer"))
                                   ? m_scopeonecore->layerSliceCount(sourceId)
                                   : 0;
        const bool canProcessStack = sourceType == QStringLiteral("stack")
                                      || sourceType == QStringLiteral("document_stack")
                                      || sliceCount > 1;
        if (!canProcessStack && m_offlineScopeCombo->currentData().toBool())
        {
            const QSignalBlocker blocker(m_offlineScopeCombo);
            m_offlineScopeCombo->setCurrentIndex(0);
        }
        const bool entireStack = m_offlineScopeCombo->currentData().toBool();
        const bool validScope = entireStack ? canProcessStack : canProcessImage;
        const bool canRun = !running && idle && hasPipeline && sourceAvailable && validScope;
        m_liveSourceCombo->setEnabled(!running && idle && liveMode);
        m_sourceCombo->setEnabled(!running && idle && !liveMode);
        m_offlineScopeCombo->setEnabled(!running && idle && !liveMode && canProcessStack);
        m_executeButton->setText(liveMode
                                      ? running ? tr("Stop Live Pipeline")
                                                : tr("Start Live Pipeline")
                                      : tr("Run Processing"));
        m_executeButton->setEnabled(liveMode
                                         ? idle && (running || anyPipelineHasSteps())
                                         : canRun);
        QString runDisabledReason;
        if (!idle)
        {
            runDisabledReason = tr("A processing run is already in progress");
        }
        else if (liveMode && !running && !anyPipelineHasSteps())
        {
            runDisabledReason = tr("Add at least one pipeline step first");
        }
        else if (!liveMode && running)
        {
            runDisabledReason = tr("Stop live processing before running a static image");
        }
        else if (!liveMode && !hasPipeline)
        {
            runDisabledReason = tr("Add at least one pipeline step first");
        }
        else if (!liveMode && !hasSource)
        {
            runDisabledReason = tr("Select a source to process");
        }
        else if (!liveMode && !sourceAvailable)
        {
            runDisabledReason = tr("The selected source is not available");
        }
        else if (!liveMode && !validScope)
        {
            runDisabledReason = tr("The selected source does not support this range");
        }
        m_executeButton->setToolTip(runDisabledReason);
        m_cancelProcessingButton->setEnabled(!idle);
    }

    void ImageProcessingWidget::syncProcessingState()
    {
        const bool running = m_scopeonecore->isRealTimeProcessingEnabled();
        if (m_processingRunning == running)
        {
            return;
        }
        m_processingRunning = running;
        if (running)
        {
            emit processingStarted();
        }
        else
        {
            emit processingStopped();
        }
    }

    void ImageProcessingWidget::updateProcessingSettings()
    {
        const int value = static_cast<int>(m_scopeonecore->processingBitDepth());
        const QSignalBlocker blocker(m_processingBitDepthCombo);
        m_processingBitDepthCombo->setCurrentIndex(m_processingBitDepthCombo->findData(value));
        const QSignalBlocker sourceBlocker(m_liveSourceCombo);
        const int sourceIndex = m_liveSourceCombo->findData(
            m_scopeonecore->realTimeProcessingSource());
        m_liveSourceCombo->setCurrentIndex(qMax(0, sourceIndex));
    }

    void ImageProcessingWidget::refreshSources()
    {
        refreshTargets();
        const QString currentType = m_sourceCombo->currentData(Qt::UserRole).toString();
        const QString currentFirst = m_sourceCombo->currentData(Qt::UserRole + 1).toString();
        const QString currentSecond = m_sourceCombo->currentData(Qt::UserRole + 2).toString();
        const QSignalBlocker blocker(m_sourceCombo);
        const QString liveSource = m_scopeonecore->realTimeProcessingSource();
        {
            const QSignalBlocker liveBlocker(m_liveSourceCombo);
            m_liveSourceCombo->clear();
            m_liveSourceCombo->addItem(tr("All preview cameras"), QString{});
            for (const QString& cameraId : m_scopeonecore->cameraIds())
            {
                m_liveSourceCombo->addItem(tr("Preview camera: %1").arg(cameraId), cameraId);
            }
            const int liveIndex = m_liveSourceCombo->findData(liveSource);
            m_liveSourceCombo->setCurrentIndex(qMax(0, liveIndex));
        }
        m_sourceCombo->clear();

        const QString activeDocumentId = m_workspace->activeDocumentId();
        for (const scopeone::core::ImageDocumentInfo& document : m_workspace->documents())
        {
            const QString sourceType = document.frameCount > 1
                                           ? QStringLiteral("document_stack")
                                           : QStringLiteral("document");
            m_sourceCombo->addItem(
                document.active ? tr("Active document: %1").arg(document.title)
                                : tr("Document: %1").arg(document.title),
                sourceType);
            const int index = m_sourceCombo->count() - 1;
            m_sourceCombo->setItemData(index, document.id, Qt::UserRole + 1);
            if (document.id == activeDocumentId)
            {
                m_sourceCombo->setCurrentIndex(index);
            }
        }

        for (const QString& layerKey : m_scopeonecore->imageSceneModel()->layerIds())
        {
            scopeone::core::DocumentLayer layer;
            if (m_scopeonecore->imageSceneModel()->findLayer(layerKey, layer))
            {
                const int slices = m_scopeonecore->layerSliceCount(layerKey);
                const QString name = layer.name.isEmpty() ? layerKey : layer.name;
                const QString title = slices > 1 ? tr("%1 (%2 slices)").arg(name).arg(slices) : name;
                m_sourceCombo->addItem(title, QStringLiteral("layer"));
                const int index = m_sourceCombo->count() - 1;
                m_sourceCombo->setItemData(index, layerKey, Qt::UserRole + 1);
            }
        }
        for (const QString& sessionId : m_scopeonecore->recordingSessionIds())
        {
            const auto session = m_scopeonecore->recordingSession(sessionId);
            if (!session)
            {
                continue;
            }
            for (const QString& cameraId : session->recordedCameraIds())
            {
                if (session->recordedFrameCount(cameraId) <= 0)
                {
                    continue;
                }
                m_sourceCombo->addItem(
                    tr("Stack: %1 / %2 (%3 frames)")
                        .arg(sessionId, cameraId)
                        .arg(session->recordedFrameCount(cameraId)),
                    QStringLiteral("stack"));
                const int index = m_sourceCombo->count() - 1;
                m_sourceCombo->setItemData(index, sessionId, Qt::UserRole + 1);
                m_sourceCombo->setItemData(index, cameraId, Qt::UserRole + 2);
            }
        }
        for (int index = 0; index < m_sourceCombo->count(); ++index)
        {
            if (m_sourceCombo->itemData(index, Qt::UserRole).toString() == currentType
                && m_sourceCombo->itemData(index, Qt::UserRole + 1).toString() == currentFirst
                && m_sourceCombo->itemData(index, Qt::UserRole + 2).toString() == currentSecond)
            {
                m_sourceCombo->setCurrentIndex(index);
                break;
            }
        }
        updateRunButtons();
    }

    void ImageProcessingWidget::onRunOfflineProcessing()
    {
        const QString sourceType = m_sourceCombo->currentData(Qt::UserRole).toString();
        const QString sourceId = m_sourceCombo->currentData(Qt::UserRole + 1).toString();
        const bool entireStack = m_offlineScopeCombo->currentData().toBool();
        m_directProcessingRequest = sourceType == QStringLiteral("layer")
                                    || sourceType == QStringLiteral("stack");
        if (entireStack)
        {
            if (sourceType == QStringLiteral("layer"))
            {
                m_offlineProcessingRequestId = m_scopeonecore->requestLayerStackProcessing(sourceId);
            }
            else if (m_directProcessingRequest)
            {
                m_offlineProcessingRequestId = m_scopeonecore->requestRecordingSessionStackProcessing(
                    sourceId, m_sourceCombo->currentData(Qt::UserRole + 2).toString());
            }
            else
            {
                m_offlineProcessingRequestId = m_workspace->processDocument(sourceId, true);
            }
        }
        else
        {
            m_offlineProcessingRequestId = m_directProcessingRequest
                                               ? m_scopeonecore->requestImageProcessing(
                                                     m_scopeonecore->graphFrame(sourceId), sourceId)
                                               : m_workspace->processDocument(sourceId, false);
        }
        if (m_offlineProcessingRequestId == 0)
        {
            finishOfflineProcessing();
            emit problem(tr("Processing Failed"),
                         entireStack ? tr("No stack is available")
                                     : tr("No image is available"));
            return;
        }
        m_processingProgress->setRange(0, 0);
        m_processingProgress->setVisible(true);
        updateRunButtons();
    }

    void ImageProcessingWidget::onCancelProcessing()
    {
        m_scopeonecore->cancelProcessingRequest(m_offlineProcessingRequestId);
    }

    // Ends the run that a result belongs to and reports a failure. True when the result can be used.
    bool ImageProcessingWidget::finishDirectProcessing(quint64 requestId, const QString& error, bool hasResult)
    {
        if (requestId != m_offlineProcessingRequestId || !m_directProcessingRequest)
        {
            return false;
        }
        finishOfflineProcessing();
        if (!error.isEmpty() || !hasResult)
        {
            emit problem(tr("Processing Failed"), error);
            return false;
        }
        return true;
    }

    void ImageProcessingWidget::finishOfflineProcessing()
    {
        m_offlineProcessingRequestId = 0;
        m_directProcessingRequest = false;
        m_processingProgress->setVisible(false);
        updateRunButtons();
    }

    bool ImageProcessingWidget::eventFilter(QObject* watched, QEvent* event)
    {
        if (event->type() != QEvent::KeyPress)
        {
            return QWidget::eventFilter(watched, event);
        }
        const int key = static_cast<QKeyEvent*>(event)->key();
        if (key != Qt::Key_Return && key != Qt::Key_Enter)
        {
            return QWidget::eventFilter(watched, event);
        }

        // The combo could forward Enter twice, and matching by name lost the selected provider.
        auto* popup = m_moduleTypeCombo->completer()->popup();
        int index = m_moduleTypeCombo->currentIndex();
        if (popup->isVisible() && popup->currentIndex().isValid())
        {
            index = m_moduleTypeCombo->findData(popup->currentIndex().data(Qt::UserRole));
        }
        else if (m_moduleTypeCombo->itemText(index) != m_moduleTypeCombo->currentText())
        {
            index = m_moduleTypeCombo->findText(m_moduleTypeCombo->currentText(), Qt::MatchContains);
        }
        popup->hide();
        if (index >= 0)
        {
            m_moduleTypeCombo->setCurrentIndex(index);
            onAddModuleClicked();
        }
        return true;
    }

    void ImageProcessingWidget::onAddModuleClicked()
    {
        if (!m_scopeonecore->addProcessingModule(m_moduleTypeCombo->currentData().toString(), m_targetCamera))
        {
            emit problem(tr("Warning"), tr("Failed to add processing module"));
            return;
        }
        updateModuleList();
        m_moduleList->setCurrentRow(m_moduleList->count() - 1);
    }

    // Whether the steps shown can be changed: those of the shared pipeline, or of a camera with its own
    bool ImageProcessingWidget::pipelineEditable() const
    {
        return m_targetCamera.isEmpty() || m_scopeonecore->hasOwnProcessingPipeline(m_targetCamera);
    }

    // Whether any pipeline, the shared one or one of a camera, has a step, which is what live processing needs
    bool ImageProcessingWidget::anyPipelineHasSteps() const
    {
        if (!m_scopeonecore->processingModules().isEmpty())
        {
            return true;
        }
        for (const QString& cameraId : m_scopeonecore->camerasWithOwnProcessingPipeline())
        {
            if (!m_scopeonecore->processingModules(cameraId).isEmpty())
            {
                return true;
            }
        }
        return false;
    }

    // Lists the cameras to choose from, hiding multi-camera controls when only one camera is active
    void ImageProcessingWidget::refreshTargets()
    {
        if (!m_targetCombo)
        {
            return;
        }
        QStringList cameras = m_scopeonecore->cameraIds();
        const QStringList customCameras = m_scopeonecore->camerasWithOwnProcessingPipeline();
        for (const QString& cameraId : customCameras)
        {
            if (!cameras.contains(cameraId))
            {
                cameras.append(cameraId);
            }
        }
        const bool showMultiCamera = cameras.size() > 1 || !customCameras.isEmpty();
        if (!showMultiCamera)
        {
            m_targetCamera.clear();
        }

        const QSignalBlocker blocker(m_targetCombo);
        m_targetCombo->clear();
        const int sharedSteps = static_cast<int>(m_scopeonecore->processingModules().size());
        m_targetCombo->addItem(
            sharedSteps > 0 ? tr("Shared (%1)").arg(sharedSteps) : tr("Shared"),
            QString{});
        for (const QString& cameraId : cameras)
        {
            if (m_scopeonecore->hasOwnProcessingPipeline(cameraId))
            {
                const int count = static_cast<int>(m_scopeonecore->processingModules(cameraId).size());
                m_targetCombo->addItem(tr("%1 (custom, %2)").arg(cameraId).arg(count), cameraId);
            }
            else
            {
                m_targetCombo->addItem(tr("%1 (uses shared)").arg(cameraId), cameraId);
            }
        }
        int index = m_targetCombo->findData(m_targetCamera);
        if (index < 0)
        {
            m_targetCamera.clear();
            index = 0;
        }
        m_targetCombo->setCurrentIndex(index);

        m_targetRowWidget->setVisible(showMultiCamera);
        const bool hasSpecificCamera = showMultiCamera && !m_targetCamera.isEmpty();
        m_customPipelineCheck->setVisible(hasSpecificCamera);
        if (hasSpecificCamera)
        {
            const bool hasOwn = m_scopeonecore->hasOwnProcessingPipeline(m_targetCamera);
            const QSignalBlocker checkBlocker(m_customPipelineCheck);
            m_customPipelineCheck->setText(tr("Use custom pipeline for %1").arg(m_targetCamera));
            m_customPipelineCheck->setChecked(hasOwn);
            m_targetInfo->setVisible(!hasOwn);
            m_targetInfo->setText(
                tr("Showing shared steps (read-only). Check the box above to customize %1 separately.")
                    .arg(m_targetCamera));
        }
        else
        {
            m_targetInfo->setVisible(false);
        }
    }

    void ImageProcessingWidget::onTargetChanged()
    {
        m_targetCamera = m_targetCombo->currentData().toString();
        refreshTargets();
        updateModuleList();
        updateConfigWidget();
        updateRunButtons();
    }

    // Gives the camera steps of its own (starting from a copy of the shared ones) or reverts it to shared
    void ImageProcessingWidget::onCustomPipelineToggled(bool enabled)
    {
        if (m_targetCamera.isEmpty())
        {
            return;
        }
        if (!enabled)
        {
            if (!m_scopeonecore->processingModules(m_targetCamera).isEmpty()
                && QMessageBox::question(this, tr("Use shared pipeline"),
                                         tr("Discard custom steps for %1 and use the shared pipeline?")
                                             .arg(m_targetCamera)) != QMessageBox::Yes)
            {
                const QSignalBlocker blocker(m_customPipelineCheck);
                m_customPipelineCheck->setChecked(true);
                return;
            }
            m_scopeonecore->setOwnProcessingPipeline(m_targetCamera, false);
        }
        else
        {
            m_scopeonecore->setOwnProcessingPipeline(m_targetCamera, true);
        }
    }

    void ImageProcessingWidget::onModuleRowsMoved(const QModelIndex&, int start, int,
                                                  const QModelIndex&, int row)
    {
        // Qt reports the insertion index before removal when dragging downward
        const int targetIndex = (row > start) ? (row - 1) : row;
        if (start == targetIndex)
        {
            return;
        }
        if (m_scopeonecore->moveProcessingModule(start, targetIndex, m_targetCamera))
        {
            m_moduleList->setCurrentRow(targetIndex);
        }
        else
        {
            updateModuleList();
        }
    }

    void ImageProcessingWidget::addModule(const QString& moduleId, const QVariantMap& parameters)
    {
        // A camera that has no steps of its own cannot take one; the step goes to the shared steps and the
        // list changes to them, so that the step can be seen
        if (!pipelineEditable())
        {
            m_targetCamera.clear();
            refreshTargets();
            updateModuleList();
        }
        if (!m_scopeonecore->addProcessingModule(moduleId, m_targetCamera))
        {
            emit problem(tr("Warning"), tr("Failed to add processing module"));
            return;
        }
        const int index = static_cast<int>(m_scopeonecore->processingModules(m_targetCamera).size()) - 1;
        m_scopeonecore->setProcessingModuleParameters(index, parameters, m_targetCamera);
        updateModuleList();
        m_moduleList->setCurrentRow(index);
    }

    // Replaces the processing by a preset, which is a recipe. A preset saved before presets were recipes
    // is the list of steps of the pipeline shown then, and its steps go to the pipeline shown now.
    void ImageProcessingWidget::applyPreset(const QJsonValue& preset)
    {
        scopeone::core::ProcessingRecipe recipe = m_scopeonecore->processingRecipe();
        QString error;
        bool read = false;
        if (preset.isArray())
        {
            QJsonArray modules;
            for (const QJsonValue& value : preset.toArray())
            {
                QJsonObject step = value.toObject();
                const QString id = step.take(QStringLiteral("id")).toString();
                int schemaVersion = scopeone::core::kProcessingModuleSchemaVersion;
                for (const ProcessingModuleDescriptor& descriptor : m_scopeonecore->availableProcessingModules())
                {
                    if (descriptor.id == id) schemaVersion = descriptor.schemaVersion;
                }
                step.insert(QStringLiteral("kind"), id);
                step.insert(QStringLiteral("schemaVersion"), schemaVersion);
                modules.append(step);
            }
            scopeone::core::ProcessingRecipe steps;
            read = scopeone::core::processingRecipeFromJson(
                {{QStringLiteral("bitDepth"), static_cast<int>(recipe.bitDepth)}, {QStringLiteral("modules"), modules}},
                steps, &error);
            if (m_targetCamera.isEmpty())
                recipe.modules = steps.modules;
            else
                recipe.cameraPipelines.insert(m_targetCamera, steps.modules);
        }
        else
        {
            read = scopeone::core::processingRecipeFromJson(preset.toObject(), recipe, &error);
        }
        if (!read || !m_scopeonecore->applyProcessingRecipe(recipe, &error))
        {
            emit problem(tr("Warning"), error);
        }
    }

    void ImageProcessingWidget::savePreset()
    {
        bool accepted = false;
        const QString name = QInputDialog::getText(this, tr("Save Preset"), tr("Name of the preset"),
                                                   QLineEdit::Normal, QString(), &accepted).trimmed();
        if (!accepted || name.isEmpty())
        {
            return;
        }
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        QJsonObject presets = loadPresets(settings);
        presets.insert(name, scopeone::core::processingRecipeToJson(m_scopeonecore->processingRecipe()));
        storePresets(settings, presets);
    }

    // The steps are listed by name as Core sorts them, each with its provider beside it, so the versions
    // of one operation are listed together, and the box finds them by any part of the name
    void ImageProcessingWidget::fillModuleTypes()
    {
        const QString current = m_moduleTypeCombo->currentData().toString();
        const QSignalBlocker blocker(m_moduleTypeCombo);
        m_moduleTypeCombo->clear();
        QHash<QString, QString> providerNames;
        for (const scopeone::core::ProcessingProviderDescriptor& provider : m_scopeonecore->processingProviders())
        {
            providerNames.insert(provider.id, provider.name);
        }
        for (const ProcessingModuleDescriptor& descriptor : m_scopeonecore->availableProcessingModules())
        {
            m_moduleTypeCombo->addItem(descriptor.name, descriptor.id);
            m_moduleTypeCombo->setItemData(m_moduleTypeCombo->count() - 1, providerNames.value(descriptor.providerId),
                                           kProviderRole);
        }
        m_moduleTypeCombo->setCurrentIndex((std::max)(0, m_moduleTypeCombo->findData(current)));
    }

    // Python modules come from scripts the user picks, wherever the scripts are kept
    void ImageProcessingWidget::fillPythonMenu()
    {
        m_pythonMenu->clear();
        connect(m_pythonMenu->addAction(tr("Add Script...")), &QAction::triggered, this, [this]()
        {
            const QString path = QFileDialog::getOpenFileName(this, tr("Add Python Script"), QString(),
                                                              tr("Python (*.py)"));
            if (path.isEmpty())
            {
                return;
            }
            // A script picked again to read its changes added another step of its first module each
            // time, so a step is added only for a script that was not added yet
            const bool readAgain = m_scopeonecore->pythonScripts().contains(QFileInfo(path).absoluteFilePath());
            QString error;
            const QStringList ids = m_scopeonecore->addPythonScript(path, &error);
            if (ids.isEmpty())
            {
                emit problem(tr("Warning"), error);
                return;
            }
            m_moduleTypeCombo->setCurrentIndex(m_moduleTypeCombo->findData(ids.first()));
            if (!readAgain)
            {
                addModule(ids.first(), {});
            }
        });
        const QStringList scripts = m_scopeonecore->pythonScripts();
        if (scripts.isEmpty())
        {
            return;
        }
        QMenu* removeMenu = m_pythonMenu->addMenu(tr("Remove Script"));
        for (const QString& script : scripts)
        {
            QAction* action = removeMenu->addAction(QFileInfo(script).fileName());
            action->setToolTip(script);
            connect(action, &QAction::triggered, this, [this, script]()
            {
                QString error;
                if (!m_scopeonecore->removePythonScript(script, &error))
                {
                    emit problem(tr("Warning"), error);
                }
            });
        }
        removeMenu->setToolTipsVisible(true);
    }

    void ImageProcessingWidget::fillPresetMenu()
    {
        m_presetMenu->clear();
        QSettings settings(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
        const QJsonObject presets = loadPresets(settings);
        connect(m_presetMenu->addAction(tr("Save Processing as Preset...")), &QAction::triggered, this,
                &ImageProcessingWidget::savePreset);
        m_presetMenu->addSeparator();
        QMenu* removeMenu = new QMenu(tr("Delete Preset"), m_presetMenu);
        for (auto it = presets.begin(); it != presets.end(); ++it)
        {
            const QString name = it.key();
            const QJsonValue preset = it.value();
            connect(m_presetMenu->addAction(name), &QAction::triggered, this, [this, preset]() { applyPreset(preset); });
            connect(removeMenu->addAction(name), &QAction::triggered, this, [name]()
            {
                QSettings stored(QStringLiteral("ScopeOne"), QStringLiteral("ScopeOne"));
                QJsonObject all = loadPresets(stored);
                all.remove(name);
                storePresets(stored, all);
            });
        }
        if (presets.isEmpty())
        {
            m_presetMenu->addAction(tr("No presets saved"))->setEnabled(false);
        }
        else
        {
            m_presetMenu->addMenu(removeMenu);
        }
        m_presetMenu->addSeparator();
        connect(m_presetMenu->addAction(tr("Import from File...")), &QAction::triggered, this, [this]()
        {
            const QString path = QFileDialog::getOpenFileName(this, tr("Import Processing"), QString(),
                                                              tr("Processing (*.json)"));
            if (path.isEmpty())
            {
                return;
            }
            QFile file(path);
            if (file.open(QIODevice::ReadOnly))
            {
                const QJsonDocument document = QJsonDocument::fromJson(file.readAll());
                applyPreset(document.isArray() ? QJsonValue(document.array()) : QJsonValue(document.object()));
            }
        });
        connect(m_presetMenu->addAction(tr("Export to File...")), &QAction::triggered, this, [this]()
        {
            const QString path = QFileDialog::getSaveFileName(this, tr("Export Processing"), QStringLiteral("processing.json"),
                                                              tr("Processing (*.json)"));
            if (path.isEmpty())
            {
                return;
            }
            QFile file(path);
            if (file.open(QIODevice::WriteOnly))
            {
                file.write(QJsonDocument(scopeone::core::processingRecipeToJson(m_scopeonecore->processingRecipe())).toJson());
            }
        });
    }

    void ImageProcessingWidget::onRemoveModuleClicked()
    {
        const int row = m_moduleList->currentRow();
        if (row < 0 || !m_scopeonecore->removeProcessingModule(row, m_targetCamera))
        {
            emit problem(tr("Warning"), tr("Failed to remove processing module"));
        }
    }

    void ImageProcessingWidget::onModuleSelectionChanged()
    {
        updateConfigWidget();
        updateRunButtons();
    }

    void ImageProcessingWidget::onModuleItemChanged(QListWidgetItem* item)
    {
        const int row = m_moduleList->row(item);
        m_scopeonecore->setProcessingModuleEnabled(row, item->checkState() == Qt::Checked, m_targetCamera);
    }

    void ImageProcessingWidget::onMoveModuleUpClicked()
    {
        const int row = m_moduleList->currentRow();
        if (row <= 0)
        {
            return;
        }
        if (m_scopeonecore->moveProcessingModule(row, row - 1, m_targetCamera))
        {
            m_moduleList->setCurrentRow(row - 1);
        }
    }

    void ImageProcessingWidget::onMoveModuleDownClicked()
    {
        const int row = m_moduleList->currentRow();
        if (row < 0 || row >= m_moduleList->count() - 1)
        {
            return;
        }
        if (m_scopeonecore->moveProcessingModule(row, row + 1, m_targetCamera))
        {
            m_moduleList->setCurrentRow(row + 1);
        }
    }

    void ImageProcessingWidget::onProcessingBitDepthChanged()
    {
        const auto depth = static_cast<scopeone::core::ProcessingBitDepth>(
            m_processingBitDepthCombo->currentData().toInt());
        if (!m_scopeonecore->setProcessingBitDepth(depth))
        {
            updateProcessingSettings();
        }
    }

    void ImageProcessingWidget::onLiveProcessingToggled(bool enabled)
    {
        const bool changed = m_scopeonecore->setRealTimeProcessingEnabled(enabled);
        updateRunButtons();
        if (!changed)
        {
            return;
        }
        qInfo().noquote() << (m_scopeonecore->isRealTimeProcessingEnabled()
                                  ? "Processing started"
                                  : "Processing stopped");
    }
}
