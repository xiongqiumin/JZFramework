#include "JZAudioDriverWindows.h"
#include "JZAudioInputWindows.h"
#include "JZAudioOutputWindows.h"
#include "JZAudioWasapiUtil.h"

JZAudioDriverWindows::JZAudioDriverWindows()
{
}

std::vector<JZAudioDeviceInfo> JZAudioDriverWindows::audioInputList()
{
    return jzwasapi::enumDevices(eCapture, true);
}

std::vector<JZAudioDeviceInfo> JZAudioDriverWindows::audioOutputList()
{
    return jzwasapi::enumDevices(eRender, false);
}

JZAudioInputImpl* JZAudioDriverWindows::createInput(JZAudioInput* parent)
{
    return new JZAudioInputWindows(parent);
}

JZAudioOutputImpl* JZAudioDriverWindows::createOutput(JZAudioOutput* parent)
{
    return new JZAudioOutputWindows(parent);
}
