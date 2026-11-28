#pragma once

#include "sensors/AtaSmartProtocol.h"

namespace lhm::ata {
Reply readSystem(PollMode mode = PollMode::Full);
}
