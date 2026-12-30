// Copied into GLFW's sources by CMakeLists.txt and used in win32_joystick.c (Mark of Kri port).
//
// Is there a controller that only DirectInput can read, such as a PlayStation one? DirectInput asks every input device of the PC
// for its name, at the start and whenever something is plugged in. A device that no longer answers (seen with a mouse) costs
// 5 seconds for each of its parts, and the game stood still for 40 s. Windows' own list, read here, asks no device.
// XInput controllers ("IG_" in the name) are read without DirectInput. In doubt: yes, as GLFW did before.
static GLFWbool mokOtherControllers(void)
{
    UINT i, count = 0;
    GLFWbool result = GLFW_FALSE;
    RAWINPUTDEVICELIST* list;

    if (GetRawInputDeviceList(NULL, &count, sizeof(*list)) != 0)
        return GLFW_TRUE;
    if (count == 0)
        return GLFW_FALSE;
    list = _glfw_calloc(count, sizeof(*list));
    if (!list)
        return GLFW_TRUE;
    count = GetRawInputDeviceList(list, &count, sizeof(*list));
    if (count == (UINT) -1) // the list grew meanwhile
        result = GLFW_TRUE;

    for (i = 0;  !result && i < count;  i++)
    {
        RID_DEVICE_INFO info;
        char name[512], *c;
        UINT size = sizeof(info);

        if (list[i].dwType != RIM_TYPEHID)
            continue;
        ZeroMemory(&info, sizeof(info));
        info.cbSize = sizeof(info);
        if ((INT) GetRawInputDeviceInfoA(list[i].hDevice, RIDI_DEVICEINFO, &info, &size) == -1)
        {
            result = GLFW_TRUE;
            break;
        }
        // Joystick, gamepad, multi-axis controller; page 2: wheels and other simulation controls
        if (!(info.hid.usUsagePage == 1 && (info.hid.usUsage == 4 || info.hid.usUsage == 5 || info.hid.usUsage == 8)) &&
            info.hid.usUsagePage != 2)
        {
            continue;
        }
        ZeroMemory(name, sizeof(name));
        size = sizeof(name) - 1;
        if ((INT) GetRawInputDeviceInfoA(list[i].hDevice, RIDI_DEVICENAME, name, &size) == -1)
        {
            result = GLFW_TRUE;
            break;
        }
        for (c = name;  *c;  c++)
        {
            if (*c >= 'a' && *c <= 'z')
                *c -= 'a' - 'A';
        }
        if (!strstr(name, "IG_"))
            result = GLFW_TRUE;
    }

    _glfw_free(list);
    return result;
}
