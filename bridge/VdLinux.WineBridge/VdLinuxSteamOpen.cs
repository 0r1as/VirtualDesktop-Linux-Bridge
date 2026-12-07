using System;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Threading;

internal static class Program
{
    private static int Main(string[] args)
    {
        string url = null;
        if (args.Length == 0)
        {
            /* Invoked as vrstartup.exe -> launch native Linux SteamVR */
            url = "steam://rungameid/250820";
        }
        else if (args[0] == "--vr-sentinel")
        {
            /* Harmless sentinel process owned by OculusStreamer's StartPid so Exit Game never kills WineBridge */
            Thread.Sleep(Timeout.Infinite);
            return 0;
        }
        else if (args[0] == "--keepalive")
        {
            /* Invoked as vrserver.exe probe by Streamer -> succeed cleanly */
            return 0;
        }
        else if (args[0].StartsWith("steam://", StringComparison.OrdinalIgnoreCase))
        {
            url = args[0];
        }
        if (string.IsNullOrEmpty(url)) return 0;

        byte[] data = Encoding.UTF8.GetBytes("VDURL:" + url);
        using (UdpClient udp = new UdpClient())
        {
            udp.Send(data, data.Length, new IPEndPoint(IPAddress.Loopback, 38899));
        }
        return 0;
    }
}
