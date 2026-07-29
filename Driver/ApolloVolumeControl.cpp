#include <DriverKit/OSSharedPtr.h>
#include <AudioDriverKit/AudioDriverKit.h>

#include "ApolloVolumeControl.h"
#include "ApolloAudioDevice.h"
#include "ApolloShared.h"

using namespace AudioDriverKit;

OSSharedPtr<ApolloVolumeControl>
ApolloVolumeControl::Create(IOUserAudioDriver *in_driver,
                            bool in_is_settable,
                            float in_decibel_value,
                            IOUserAudioLevelControlRange in_decibel_range,
                            IOUserAudioObjectPropertyElement in_control_element,
                            IOUserAudioObjectPropertyScope in_control_scope,
                            IOUserAudioClassID in_control_class_id)
{
    auto control = OSSharedPtr(OSTypeAlloc(ApolloVolumeControl), OSNoRetain);
    if (!control) {
        return nullptr;
    }
    if (!control->init(in_driver, in_is_settable, in_decibel_value, in_decibel_range,
                       in_control_element, in_control_scope, in_control_class_id)) {
        return nullptr;
    }
    return control;
}

kern_return_t
ApolloVolumeControl::HandleChangeDecibelValue(float in_decibel_value)
{
    ApolloAudioDevice *owner = apolloVolumeOwnerGet();
    if (owner != nullptr) {
        owner->ApplyVolumeDecibel(in_decibel_value);
    }
    return SetDecibelValue(in_decibel_value);
}

kern_return_t
ApolloVolumeControl::HandleChangeScalarValue(float in_scalar_value)
{
    ApolloAudioDevice *owner = apolloVolumeOwnerGet();
    if (owner != nullptr) {
        owner->ApplyVolumeScalar(in_scalar_value);
    }
    return SetScalarValue(in_scalar_value);
}
