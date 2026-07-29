#include <os/log.h>
#include <DriverKit/IOLib.h>
#include <DriverKit/IOService.h>

#include "ApolloDriver.h"

bool
ApolloDriver::init(void)
{
    if (!super::init()) {
        return false;
    }
    return true;
}

kern_return_t
IMPL(ApolloDriver, Start)
{
    kern_return_t ret = Start(provider, SUPERDISPATCH);
    if (ret != kIOReturnSuccess) {
        return ret;
    }

    os_log(OS_LOG_DEFAULT, "ApolloDriver: started, matched Apollo PCI device");

    RegisterService();
    return kIOReturnSuccess;
}

kern_return_t
IMPL(ApolloDriver, Stop)
{
    return Stop(provider, SUPERDISPATCH);
}
