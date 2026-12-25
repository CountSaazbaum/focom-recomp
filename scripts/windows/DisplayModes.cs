using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace Focom
{
    // Fixed public portion of the display variant of DEVMODEW, no driver data.
    [StructLayout(LayoutKind.Explicit, Size = 220)]
    public struct DisplayMode
    {
        [FieldOffset(68)] public ushort Size;
        [FieldOffset(70)] public ushort DriverExtra;
        [FieldOffset(72)] public uint Fields;
        [FieldOffset(84)] public int Orientation;
        [FieldOffset(168)] public int BitsPerPixel;
        [FieldOffset(172)] public int Width;
        [FieldOffset(176)] public int Height;
        [FieldOffset(180)] public uint Flags;
        [FieldOffset(184)] public int Hz;
    }

    public static class DisplayModes
    {
        const int CurrentSettings = -1;
        const uint Interlaced = 2, Test = 2, Fullscreen = 4;
        const uint BitsPerPixel = 0x40000, Width = 0x80000, Height = 0x100000,
                   DisplayFlags = 0x200000, Frequency = 0x400000;

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        static extern bool EnumDisplaySettings(string device, int index, ref DisplayMode mode);

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        static extern int ChangeDisplaySettingsEx(string device, ref DisplayMode mode,
                                                  IntPtr window, uint flags, IntPtr param);

        static bool Read(string device, int index, out DisplayMode mode)
        {
            mode = new DisplayMode { Size = (ushort)Marshal.SizeOf<DisplayMode>() };
            return EnumDisplaySettings(device, index, ref mode);
        }

        public static DisplayMode Current(string device)
        {
            DisplayMode mode;
            if (!Read(device, CurrentSettings, out mode))
                throw new InvalidOperationException("Windows konnte den Anzeigemodus nicht ermitteln.");
            return mode;
        }

        public static int Change(string device, DisplayMode mode, bool testOnly)
        {
            // Do not change the primary output, layout or registry defaults.
            mode.Fields = BitsPerPixel | Width | Height | DisplayFlags | Frequency;
            mode.DriverExtra = 0;
            return ChangeDisplaySettingsEx(device, ref mode, IntPtr.Zero,
                                           testOnly ? Test : Fullscreen, IntPtr.Zero);
        }

        public static DisplayMode[] Supported(string device, int width, int height, DisplayMode current)
        {
            var modes = new SortedDictionary<int, DisplayMode>();
            DisplayMode mode;
            for (int i = 0; Read(device, i, out mode); i++)
            {
                if (mode.Width != width || mode.Height != height || mode.Hz <= 1 ||
                    mode.BitsPerPixel != current.BitsPerPixel || mode.Orientation != current.Orientation ||
                    (mode.Flags & Interlaced) != 0 || modes.ContainsKey(mode.Hz)) continue;
                if (Change(device, mode, true) == 0) modes.Add(mode.Hz, mode);
            }
            var result = new DisplayMode[modes.Count];
            modes.Values.CopyTo(result, 0);
            return result;
        }
    }
}
