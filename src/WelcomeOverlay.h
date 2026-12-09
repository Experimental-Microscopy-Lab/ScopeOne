#pragma once

#include <QWidget>

class QPushButton;
class QVBoxLayout;

namespace scopeone::ui
{
    // What the viewer shows while nothing is open: the ways to start and the recent files
    class WelcomeOverlay : public QWidget
    {
        Q_OBJECT

    public:
        explicit WelcomeOverlay(QWidget* parent);

        // Lists the recent images and configurations again
        void setRecent(const QStringList& images, const QStringList& configurations);
        // Offers a one-click Try Demo button when a bundled demo configuration exists
        void setDemoConfiguration(const QString& path);

    signals:
        void openImageRequested();
        void loadConfigurationRequested();
        void newConfigurationRequested();
        void imageChosen(const QString& path);
        void configurationChosen(const QString& path);
        void closeRequested();

    protected:
        void paintEvent(QPaintEvent* event) override;
        void keyPressEvent(QKeyEvent* event) override;

    private:
        QWidget* m_recentHost{nullptr};
        QVBoxLayout* m_recentLayout{nullptr};
        QPushButton* m_demoButton{nullptr};
        QString m_demoConfigPath;
    };
}
