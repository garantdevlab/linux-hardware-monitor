#include "app/DataSession.h"

namespace {
lhm::DataSessionHooks& registeredHooks()
{
    static lhm::DataSessionHooks hooks;
    return hooks;
}
}

namespace lhm {
const DataSessionHooks& dataSessionHooks()
{
    return registeredHooks();
}

void setDataSessionHooks(DataSessionHooks hooks)
{
    registeredHooks() = hooks;
}
}
