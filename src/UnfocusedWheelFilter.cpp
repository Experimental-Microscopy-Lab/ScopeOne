#include "UnfocusedWheelFilter.h"

#include <QAbstractSpinBox>
#include <QComboBox>
#include <QEvent>

namespace scopeone::ui
{
    namespace
    {
        class UnfocusedWheelFilter final : public QObject
        {
        public:
            using QObject::QObject;

        protected:
            bool eventFilter(QObject* watched, QEvent* event) override
            {
                if (event->type() == QEvent::Wheel && !static_cast<QWidget*>(watched)->hasFocus())
                {
                    event->ignore();
                    return true;
                }
                return false;
            }
        };
    }

    void installUnfocusedWheelFilter(QWidget* root)
    {
        auto* filter = new UnfocusedWheelFilter(root);
        for (QWidget* widget : root->findChildren<QWidget*>())
        {
            if (qobject_cast<QAbstractSpinBox*>(widget) || qobject_cast<QComboBox*>(widget))
            {
                widget->setFocusPolicy(Qt::StrongFocus);
                widget->installEventFilter(filter);
            }
        }
    }
}
