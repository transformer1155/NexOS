# set_default_audio.ps1 - switch/query the Windows default RENDER device via
# the official Core Audio COM API.  All COM interop lives in a C# helper so the
# interface casts happen in C# (PowerShell 5.1 cannot cast COM objects to
# Add-Type interfaces reliably).
#   .\set_default_audio.ps1 -Match "CABLE Input"   -> VB-Cable
#   .\set_default_audio.ps1 -Match "Realtek"      -> switch back
#   .\set_default_audio.ps1 -Query                -> print current default id+name
param([string]$Match = "", [switch]$Query)

$ErrorActionPreference = "Stop"
Add-Type -Language CSharp -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
using Microsoft.Win32;

public static class AudioDefault {
    [ComImport, Guid("A95664D2-9614-4F35-A746-DE8DB63617E6"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDeviceEnumerator {
        int EnumAudioEndpoints(int dataFlow, int dwStateMask, out IntPtr ppDevices);
        int GetDefaultAudioEndpoint(int dataFlow, int role, out IMMDevice ppDevice);
        int GetDevice([MarshalAs(UnmanagedType.LPWStr)] string pwstrId, out IMMDevice ppDevice);
        int RegisterEndpointNotificationCallback(IntPtr pClient);
        int UnregisterEndpointNotificationCallback(IntPtr pClient);
    }
    [ComImport, Guid("D666063F-1587-4E43-81F1-B948E807363F"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IMMDevice {
        int Activate(ref Guid iid, int dwClsCtx, IntPtr pActivationParams, [MarshalAs(UnmanagedType.IUnknown)] out object ppInterface);
        int OpenPropertyStore(int stgm, out IntPtr ppProperties);
        int GetId([MarshalAs(UnmanagedType.LPWStr)] out string ppstrId);
        int GetState(out int pdwState);
    }
    [ComImport, Guid("F8679F50-850A-41CF-9C72-430F290290C8"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IPolicyConfig {
        int GetVersion(out uint pdwVersion);
        int GetMixFormat([MarshalAs(UnmanagedType.LPWStr)] string pwstrDeviceId, out IntPtr ppFormat);
        int GetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string pwstrDeviceId, int bDefault, out IntPtr ppFormat);
        int ResetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string pwstrDeviceId);
        int SetDeviceFormat([MarshalAs(UnmanagedType.LPWStr)] string pwstrDeviceId, IntPtr pEndpointFormat, IntPtr pMixFormat);
        int GetPeriodicityHint([MarshalAs(UnmanagedType.LPWStr)] string pwstrDeviceId, out IntPtr ppHint);
        int SetDefaultEndpoint([MarshalAs(UnmanagedType.LPWStr)] string pwstrDeviceId, int role);
        int SetEndpointVisibility([MarshalAs(UnmanagedType.LPWStr)] string pwstrDeviceId, int bVisible);
    }

    const string K = @"HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\Render";
    const string PKEY_FRIENDLY = "{b3f8fa53-0004-438e-9003-51a46e139bfc},6";

    static IMMDeviceEnumerator Enum() {
        Type t = Type.GetTypeFromCLSID(new Guid("BCDE0395-E52F-467C-8E3D-C4579291692E"));
        return (IMMDeviceEnumerator)Activator.CreateInstance(t);
    }
    static string NameOf(string id) {
        try { return (string)Registry.GetValue(K + "\\" + id + "\\Properties", PKEY_FRIENDLY, ""); }
        catch { return ""; }
    }
    public static string Query() {
        string[] roles = { "console", "multimedia", "communications" };
        string res = "";
        for (int role = 0; role < 3; role++) {
            IMMDevice dev = null;
            int hr = Enum().GetDefaultAudioEndpoint(0, role, out dev);
            if (hr != 0 || dev == null) { res += roles[role] + "=NONE(hr=0x" + hr.ToString("X8") + ") "; continue; }
            string id = ""; dev.GetId(out id);
            res += roles[role] + "=" + id + "|" + NameOf(id) + "  ";
        }
        return res;
    }
    public static string SetMatch(string match) {
        // enumerate render endpoints from the registry, pick first ACTIVE whose friendly name matches
        string target = null, targetName = null;
        RegistryKey root = Registry.LocalMachine.OpenSubKey(@"SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\Render");
        foreach (string id in root.GetSubKeyNames()) {
            try {
                object st = Registry.GetValue(K + "\\" + id, "DeviceState", -1);
                if ((int)st != 1) continue;                     // 1 = ACTIVE
                string nm = NameOf(id);
                // match by GUID substring (id) OR friendly name
                if (id.IndexOf(match, StringComparison.OrdinalIgnoreCase) >= 0 ||
                    nm.IndexOf(match, StringComparison.OrdinalIgnoreCase) >= 0) {
                    target = id; targetName = nm; break;
                }
            } catch {}
        }
        if (target == null) return "NOT_FOUND:" + match;
        // SetDefaultEndpoint wants the full endpoint id "{0.0.0.00000000}.{guid}",
        // not the bare registry-key GUID.
        string fullId = "{0.0.0.00000000}." + target;
        Type t = Type.GetTypeFromCLSID(new Guid("870AF99C-171D-4F9E-AF0D-E63DF40C2BC9"));
        IPolicyConfig pc = (IPolicyConfig)Activator.CreateInstance(t);
        string r = "";
        for (int role = 0; role < 3; role++) {
            int hr = pc.SetDefaultEndpoint(fullId, role);
            r += "role" + role + "=0x" + hr.ToString("X8") + " ";
        }
        return "OK:" + targetName + "|" + fullId + " " + r;
    }
}
'@
if ($Query) { [AudioDefault]::Query(); exit 0 }
if (-not $Match) { "no -Match given"; exit 1 }
[AudioDefault]::SetMatch($Match)
