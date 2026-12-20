using System;
using System.Runtime.InteropServices;

namespace NightPlayerNanoInfoScanner.Services
{
    /// <summary>
    /// Vista+ 的现代文件夹选择对话框（IFileOpenDialog + FOS_PICKFOLDERS）。
    /// 比 WinForms 的 FolderBrowserDialog 好看得多，也不需要引用 WinForms。
    /// </summary>
    public static class FolderPicker
    {
        public static string PickFolder(IntPtr ownerHandle, string title, string initialPath)
        {
            IFileDialog dialog = null;
            IShellItem initialFolder = null;
            IShellItem resultItem = null;

            try
            {
                dialog = (IFileDialog)Activator.CreateInstance(
                    Type.GetTypeFromCLSID(new Guid("DC1C5A9C-E88A-4DDE-A5A1-60F82A20AEF7")));

                dialog.SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
                if (!string.IsNullOrEmpty(title))
                {
                    dialog.SetTitle(title);
                }
                dialog.SetOkButtonLabel("选择此文件夹");

                if (!string.IsNullOrEmpty(initialPath))
                {
                    var iidShellItem = new Guid("43826D1E-E718-42EE-BC55-A1E261C37BFE");
                    if (SHCreateItemFromParsingName(initialPath, IntPtr.Zero, ref iidShellItem, out initialFolder) == 0)
                    {
                        dialog.SetFolder(initialFolder);
                    }
                }

                int hr = dialog.Show(ownerHandle);
                if (hr != 0)
                {
                    return null; // 用户取消
                }

                dialog.GetResult(out resultItem);
                if (resultItem == null)
                {
                    return null;
                }

                resultItem.GetDisplayName(SIGDN_FILESYSPATH, out IntPtr namePointer);
                try
                {
                    return namePointer == IntPtr.Zero ? null : Marshal.PtrToStringUni(namePointer);
                }
                finally
                {
                    if (namePointer != IntPtr.Zero)
                    {
                        Marshal.FreeCoTaskMem(namePointer);
                    }
                }
            }
            catch
            {
                return null;
            }
            finally
            {
                Release(resultItem);
                Release(initialFolder);
                Release(dialog);
            }
        }

        private static void Release(object comObject)
        {
            if (comObject != null && Marshal.IsComObject(comObject))
            {
                try
                {
                    Marshal.ReleaseComObject(comObject);
                }
                catch
                {
                    // 忽略
                }
            }
        }

        private const uint FOS_PICKFOLDERS = 0x00000020;
        private const uint FOS_FORCEFILESYSTEM = 0x00000040;
        private const uint FOS_PATHMUSTEXIST = 0x00000800;
        private const uint SIGDN_FILESYSPATH = 0x80058000;

        [DllImport("shell32.dll", CharSet = CharSet.Unicode, PreserveSig = true)]
        private static extern int SHCreateItemFromParsingName(
            [MarshalAs(UnmanagedType.LPWStr)] string pszPath,
            IntPtr pbc,
            ref Guid riid,
            [MarshalAs(UnmanagedType.Interface)] out IShellItem ppv);

        [ComImport]
        [Guid("42f85136-db7e-439c-85f1-e4075d135fc8")]
        [InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
        private interface IFileDialog
        {
            [PreserveSig]
            int Show(IntPtr parent);

            void SetFileTypes(uint cFileTypes, IntPtr rgFilterSpec);
            void SetFileTypeIndex(uint iFileType);
            void GetFileTypeIndex(out uint piFileType);
            void Advise(IntPtr pfde, out uint pdwCookie);
            void Unadvise(uint dwCookie);
            void SetOptions(uint fos);
            void GetOptions(out uint pfos);
            void SetDefaultFolder(IShellItem psi);
            void SetFolder(IShellItem psi);
            void GetFolder(out IShellItem ppsi);
            void GetCurrentSelection(out IShellItem ppsi);
            void SetFileName([MarshalAs(UnmanagedType.LPWStr)] string pszName);
            void GetFileName([MarshalAs(UnmanagedType.LPWStr)] out string pszName);
            void SetTitle([MarshalAs(UnmanagedType.LPWStr)] string pszTitle);
            void SetOkButtonLabel([MarshalAs(UnmanagedType.LPWStr)] string pszText);
            void SetFileNameLabel([MarshalAs(UnmanagedType.LPWStr)] string pszLabel);
            void GetResult(out IShellItem ppsi);
            void AddPlace(IShellItem psi, int fdap);
            void SetDefaultExtension([MarshalAs(UnmanagedType.LPWStr)] string pszDefaultExtension);
            void Close(int hr);
            void SetClientGuid(ref Guid guid);
            void ClearClientData();
            void SetFilter(IntPtr pFilter);
        }

        [ComImport]
        [Guid("43826d1e-e718-42ee-bc55-a1e261c37bfe")]
        [InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
        private interface IShellItem
        {
            void BindToHandler(IntPtr pbc, ref Guid bhid, ref Guid riid, out IntPtr ppv);
            void GetParent(out IShellItem ppsi);
            void GetDisplayName(uint sigdnName, out IntPtr ppszName);
            void GetAttributes(uint sfgaoMask, out uint psfgaoAttribs);
            void Compare(IShellItem psi, uint hint, out int piOrder);
        }
    }
}
