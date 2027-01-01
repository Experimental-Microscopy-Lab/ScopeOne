#pragma once

class QWidget;

namespace scopeone::ui
{
    // Lets the wheel scroll a panel instead of changing the spin boxes and combo boxes in root
    // that do not have the focus
    void installUnfocusedWheelFilter(QWidget* root);
}
