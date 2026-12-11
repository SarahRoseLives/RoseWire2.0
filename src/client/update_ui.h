#pragma once

#include "client/updater.h"

namespace rw {

class UpdateUi {
public:
    explicit UpdateUi(Updater& updater) : updater_(updater) {}

    // Returns true when the application should close so the update can apply.
    bool draw();

private:
    Updater& updater_;
    bool dismissed_ = false;
    bool restartRequested_ = false;
    std::string notifiedVersion_;
    std::string applyError_;
};

} // namespace rw
