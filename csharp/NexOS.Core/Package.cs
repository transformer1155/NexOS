// =====================================================================
//  Package.cs - Managed Package Manager API for NexOS
// =====================================================================

using System;
using System.Text;

namespace NexOS.Core
{
    public static class PackageManager
    {
        // Native icall signatures
        [InternalCall]
        private static extern int pkg_list(StringBuilder buf, int bufsize);

        [InternalCall]
        private static extern int pkg_info(string id, StringBuilder buf, int bufsize);

        [InternalCall]
        private static extern int pkg_install(string path, int fs_type);

        [InternalCall]
        private static extern int pkg_uninstall(string id);

        [InternalCall]
        private static extern int pkg_load(string id);

        [InternalCall]
        private static extern int pkg_unload(string id);

        [InternalCall]
        private static extern int pkg_check_perm(string id, uint capability);

        [InternalCall]
        private static extern int pkg_set_perm(string id, string perm, int value);

        [InternalCall]
        private static extern int pkg_search(string query, StringBuilder buf, int bufsize);

        [InternalCall]
        private static extern int pkg_check_updates(StringBuilder buf, int bufsize);

        [InternalCall]
        private static extern int pkg_sync_repo();

        // ---- Public API -------------------------------------------------

        public static PackageInfo[] List()
        {
            var sb = new StringBuilder(8192);
            int n = pkg_list(sb, sb.Capacity);
            if (n <= 0) return new PackageInfo[0];
            return Json.ParseArray<PackageInfo>(sb.ToString());
        }

        public static PackageInfo GetInfo(string id)
        {
            var sb = new StringBuilder(4096);
            int n = pkg_info(id, sb, sb.Capacity);
            if (n <= 0) return null;
            return Json.Parse<PackageInfo>(sb.ToString());
        }

        public static bool Install(string nxpkgPath, int fsType = 1)
        {
            int result = pkg_install(nxpkgPath, fsType);
            return result == 0;
        }

        public static bool Uninstall(string id)
        {
            int result = pkg_uninstall(id);
            return result == 0;
        }

        public static int Load(string id)
        {
            return pkg_load(id);
        }

        public static bool Unload(string id)
        {
            int result = pkg_unload(id);
            return result == 0;
        }

        public static bool HasCapability(string id, PackageCapability cap)
        {
            int result = pkg_check_perm(id, (uint)cap);
            return result != 0;
        }

        public static bool SetPermission(string id, string permissionKey, PermissionLevel level)
        {
            int result = pkg_set_perm(id, permissionKey, (int)level);
            return result == 0;
        }

        public static PackageInfo[] Search(string query)
        {
            var sb = new StringBuilder(8192);
            int n = pkg_search(query, sb, sb.Capacity);
            if (n <= 0) return new PackageInfo[0];
            return Json.ParseArray<PackageInfo>(sb.ToString());
        }

        public static UpdateInfo[] CheckUpdates()
        {
            var sb = new StringBuilder(8192);
            int n = pkg_check_updates(sb, sb.Capacity);
            if (n <= 0) return new UpdateInfo[0];
            return Json.ParseArray<UpdateInfo>(sb.ToString());
        }

        public static bool SyncRepository()
        {
            int result = pkg_sync_repo();
            return result == 0;
        }

        // ---- Data types -------------------------------------------------

        public enum PackageCapability : uint
        {
            FsRead = 0x00000001,
            FsWrite = 0x00000002,
            FsMkdir = 0x00000004,
            FsRemove = 0x00000008,
            NetHttp = 0x00000010,
            NetTcp = 0x00000020,
            NetUdp = 0x00000040,
            GuiWindow = 0x00000100,
            GuiNotification = 0x00000200,
            ClipboardRead = 0x00001000,
            ClipboardWrite = 0x00002000,
            AudioPlay = 0x00010000,
            AudioRecord = 0x00020000,
            HwUsb = 0x00100000,
            HwGpio = 0x00200000,
            SysExec = 0x01000000,
            SysReboot = 0x02000000,
            SysShutdown = 0x04000000,
        }

        public enum PermissionLevel
        {
            Deny = 0,
            Prompt = 1,
            Allow = 2,
        }

        public struct PackageInfo
        {
            public string id;
            public string name;
            public string version;
            public string description;
            public string author;
            public string license;
            public string url;
            public PackageCapability capabilities;
            public DependencyInfo[] dependencies;
            public DesktopEntry desktop;
            public SandboxInfo sandbox;
            public uint install_time;
            public bool active;
            public int clr_slot;
        }

        public struct DependencyInfo
        {
            public string id;
            public string version;  // semver range
            public bool optional;
        }

        public struct DesktopEntry
        {
            public string categories;
            public string mime_types;
            public string icon;
            public bool startup_notify;
        }

        public struct SandboxInfo
        {
            public string type;
            public int max_heap_mb;
            public int max_windows;
            public bool network_isolated;
        }

        public struct UpdateInfo
        {
            public string id;
            public string current_version;
            public string latest_version;
            public string url;
            public uint size;
            public string changelog;
        }
    }
}