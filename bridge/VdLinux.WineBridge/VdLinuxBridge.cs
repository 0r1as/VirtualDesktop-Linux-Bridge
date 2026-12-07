using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.MemoryMappedFiles;
using System.Net;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Runtime.Serialization;
using System.ServiceModel;
using System.Threading;

namespace VirtualDesktop.Interfaces
{
    public enum OpenXRRuntime
    {
        Automatic,
        SteamVR,
        VDXR
    }

    public struct KeyboardInput
    {
        public byte Input0;
        public byte Input1;
        public byte Input2;
        public byte Input3;
        public byte Input4;
        public byte Input5;
        public byte Input6;
        public byte Input7;
    }

    [DataContract]
    public sealed class MonitorInfo
    {
        [DataMember] public int ContextID { get; set; }
        [DataMember] public string ID { get; set; }
        [DataMember] public string Name { get; set; }
        [DataMember] public string DeviceName { get; set; }
        [DataMember] public int X { get; set; }
        [DataMember] public int Y { get; set; }
        [DataMember] public int Width { get; set; }
        [DataMember] public int Height { get; set; }
        [DataMember] public int DisplayFrequency { get; set; }
        [DataMember] public float DpiScale { get; set; }
        [DataMember] public long AdapterLuid { get; set; }
        [DataMember] public int AdapterIndex { get; set; }
        [DataMember] public int OutputIndex { get; set; }
        [DataMember] public bool IsPrimary { get; set; }
        [DataMember] public bool IsPortrait { get; set; }
        [DataMember] public bool OriginalIsPortrait { get; set; }
        [DataMember] public bool IsVirtual { get; set; }
    }

    [ServiceContract]
    public interface IServiceManager
    {
        [OperationContract(IsOneWay = true)] void Connect(int processID);
        [OperationContract(IsOneWay = true)] void Disconnect(int processID);
        [OperationContract(IsOneWay = true)] void UseRealtimePriority(int processID, bool value);
        [OperationContract(IsOneWay = true)] void DisableProcessThrottling(int processID, bool increaseGpuPriority);
        [OperationContract] void EnableAppInitDlls(bool value);
        [OperationContract(IsOneWay = true)] void RestoreControllerModels();
        [OperationContract] void RestartOVRService();
        [OperationContract] bool CreateSymbolicLink(string path, string targetPath);
        [OperationContract] bool EnableVirtualPlaybackDevice(bool value);
        [OperationContract] void SetOpenXRRuntime(OpenXRRuntime runtime, string baseControllerType, string customControllerType);
        [OperationContract] bool FixHostsFile();
        [OperationContract] bool InstallNcmDriver();
        [OperationContract] bool FixLenovoNetFilter();
        [OperationContract] bool DisableHags();
    }

    [ServiceContract]
    public interface IVirtualMonitor
    {
        [OperationContract] bool Add();
        [OperationContract] bool Remove();
        [OperationContract] void AddIfNecessary(int monitorCount);
    }

    [ServiceContract]
    public interface IAudioService
    {
        [OperationContract] void SetVirtualAudioDeviceRender(int processId, bool setAsDefault);
        [OperationContract] void SetVirtualAudioDeviceCapture(int processId, bool setAsDefault);
        [OperationContract] string GetRenderDeviceId();
        [OperationContract(IsOneWay = true)] void DisableOculusVirtualDevices();
        [OperationContract(IsOneWay = true)] void RestoreDefaultAudioDeviceRender(int processId);
        [OperationContract(IsOneWay = true)] void RestoreDefaultAudioDeviceCapture(int processId);
        [OperationContract(IsOneWay = true)] void RestoreDefaultAudioDevices(int processId);
    }

    [ServiceContract]
    public interface IInputInjection
    {
        [OperationContract] void Connect(bool useTouchInput);
        [OperationContract(IsOneWay = true)] void InjectKeyboardInput(KeyboardInput input);
        [OperationContract(IsOneWay = true)] void InjectScrollInput(int scrollX, int scrollY);
        [OperationContract(IsOneWay = true)] void UseTouchInput(bool value);
        [OperationContract(IsOneWay = true)] void UseGamepadEmulation(bool value);
        [OperationContract(IsOneWay = true)] void ReleaseInput();
        [OperationContract(IsOneWay = true)] void Disconnect();
    }

    [ServiceContract]
    public interface IMonitorDuplication
    {
        [OperationContract(IsOneWay = true)] void BeginSession(int width, int height, int displayFrequency, bool isMauiDevice);
        [OperationContract(IsOneWay = true)] void EndSession();
        [OperationContract] MonitorInfo[] GetMonitors();
        [OperationContract] MonitorInfo GetPrimaryMonitor();
        [OperationContract] IntPtr BeginCapture(int contextID, string monitorID, long hmdAdapterLuid, bool drawCursor);
        [OperationContract(IsOneWay = true)] void EndCapture(int contextID, string monitorID, bool drawCursor);
        [OperationContract(IsOneWay = true)] void SuspendCapture(int contextID, string monitorID);
        [OperationContract(IsOneWay = true)] void ResumeCapture(int contextID, string monitorID);
        [OperationContract(IsOneWay = true)] void SetMonitorPortrait(string monitorID, bool portrait, bool permanent);
    }
}

namespace VdLinux.WineBridge
{
    using VirtualDesktop.Interfaces;

    internal sealed class SharedFrameProducer : IDisposable
    {
        private const int D3D_DRIVER_TYPE_HARDWARE = 1;
        private const uint D3D11_SDK_VERSION = 7;
        private const uint DXGI_FORMAT_B8G8R8A8_UNORM = 87;
        private const uint D3D11_USAGE_DEFAULT = 0;
        private const uint D3D11_BIND_SHADER_RESOURCE = 8;
        private const uint D3D11_BIND_RENDER_TARGET = 32;
        private const uint D3D11_RESOURCE_MISC_SHARED = 2;

        private static readonly Guid IID_IDXGIDevice = new Guid("54ec77fa-1377-44e6-8c32-88fd5f44c84c");
        private static readonly Guid IID_IDXGIResource = new Guid("035f3ab4-482e-4e50-b41f-8a7f8bd8960b");
        private static readonly Guid IID_ID3D11Texture2D = new Guid("6f15aaf2-d208-4e89-9ab4-489535d34f9c");
        private static readonly Guid IID_IDXGIKeyedMutex = new Guid("9d8e1289-d7b3-465f-8126-250e349af85d");

        [StructLayout(LayoutKind.Sequential)]
        private struct DXGI_SAMPLE_DESC
        {
            public uint Count;
            public uint Quality;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct D3D11_TEXTURE2D_DESC
        {
            public uint Width;
            public uint Height;
            public uint MipLevels;
            public uint ArraySize;
            public uint Format;
            public DXGI_SAMPLE_DESC SampleDesc;
            public uint Usage;
            public uint BindFlags;
            public uint CPUAccessFlags;
            public uint MiscFlags;
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        private struct DXGI_ADAPTER_DESC
        {
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)]
            public string Description;
            public uint VendorId;
            public uint DeviceId;
            public uint SubSysId;
            public uint Revision;
            public UIntPtr DedicatedVideoMemory;
            public UIntPtr DedicatedSystemMemory;
            public UIntPtr SharedSystemMemory;
            public long AdapterLuid;
        }

        [StructLayout(LayoutKind.Sequential)]
        private struct D3D11_QUERY_DESC
        {
            public uint Query;
            public uint MiscFlags;
        }

        [DllImport("d3d11.dll")]
        private static extern int D3D11CreateDevice(
            IntPtr pAdapter,
            int DriverType,
            IntPtr Software,
            uint Flags,
            IntPtr pFeatureLevels,
            uint FeatureLevels,
            uint SDKVersion,
            out IntPtr ppDevice,
            out int pFeatureLevel,
            out IntPtr ppImmediateContext);

        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate int QueryInterfaceFn(IntPtr self, ref Guid riid, out IntPtr ppv);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate uint ReleaseFn(IntPtr self);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate int CreateTexture2DFn(IntPtr device, ref D3D11_TEXTURE2D_DESC desc, IntPtr initialData, out IntPtr texture);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate int CreateQueryFn(IntPtr device, ref D3D11_QUERY_DESC desc, out IntPtr query);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate int OpenSharedResourceFn(IntPtr device, IntPtr hResource, ref Guid riid, out IntPtr ppResource);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate void GetTexture2DDescFn(IntPtr tex, out D3D11_TEXTURE2D_DESC desc);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate int GetSharedHandleFn(IntPtr dxgiRes, out IntPtr handle);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate int GetAdapterFn(IntPtr dxgiDev, out IntPtr adapter);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate int GetDescFn(IntPtr adapter, out DXGI_ADAPTER_DESC desc);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate void EndFn(IntPtr ctx, IntPtr asyncObj);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate int GetDataFn(IntPtr ctx, IntPtr asyncObj, IntPtr pData, uint dataSize, uint getDataFlags);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate void UpdateSubresourceFn(IntPtr ctx, IntPtr dstRes, uint dstSubres, IntPtr dstBox, IntPtr srcData, uint srcRowPitch, uint srcDepthPitch);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate void FlushFn(IntPtr ctx);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate int AcquireSyncFn(IntPtr km, ulong key, uint dwMilliseconds);
        [UnmanagedFunctionPointer(CallingConvention.StdCall)]
        private delegate int ReleaseSyncFn(IntPtr km, ulong key);

        private static T GetVtbl<T>(IntPtr comObj, int index)
        {
            IntPtr vtbl = Marshal.ReadIntPtr(comObj);
            IntPtr fn = Marshal.ReadIntPtr(vtbl, index * IntPtr.Size);
            return (T)(object)Marshal.GetDelegateForFunctionPointer(fn, typeof(T));
        }

        private static void SafeRelease(ref IntPtr p)
        {
            if (p != IntPtr.Zero)
            {
                GetVtbl<ReleaseFn>(p, 2)(p);
                p = IntPtr.Zero;
            }
        }

        private IntPtr _device;
        private IntPtr _context;
        private IntPtr _eventQuery;
        private IntPtr _texture;
        private IntPtr _keyedMutex;
        private IntPtr _sharedHandle;
        private Thread _pumpThread;
        private volatile bool _running;
        private volatile bool _paused;

        public int Width { get; private set; }
        public int Height { get; private set; }
        public long AdapterLuid { get; private set; }
        public IntPtr SharedHandle { get { return _sharedHandle; } }

        public SharedFrameProducer(int width, int height)
        {
            Width = width;
            Height = height;

            int fl;
            int hr = D3D11CreateDevice(IntPtr.Zero, D3D_DRIVER_TYPE_HARDWARE, IntPtr.Zero, 0,
                IntPtr.Zero, 0, D3D11_SDK_VERSION, out _device, out fl, out _context);
            if (hr < 0)
                throw new InvalidOperationException("D3D11CreateDevice failed: 0x" + hr.ToString("X8"));

            Guid iidDev = IID_IDXGIDevice;
            IntPtr dxgiDev;
            if (GetVtbl<QueryInterfaceFn>(_device, 0)(_device, ref iidDev, out dxgiDev) == 0)
            {
                IntPtr adapter;
                if (GetVtbl<GetAdapterFn>(dxgiDev, 7)(dxgiDev, out adapter) == 0)
                {
                    DXGI_ADAPTER_DESC adesc;
                    if (GetVtbl<GetDescFn>(adapter, 8)(adapter, out adesc) == 0)
                    {
                        AdapterLuid = adesc.AdapterLuid;
                        Console.WriteLine(string.Format("[Bridge] D3D11 adapter: {0} (Vendor=0x{1:X4}, LUID=0x{2:X16}, FL=0x{3:X})",
                            adesc.Description, adesc.VendorId, AdapterLuid, fl));
                    }
                    SafeRelease(ref adapter);
                }
                SafeRelease(ref dxgiDev);
            }

            D3D11_TEXTURE2D_DESC tdesc = new D3D11_TEXTURE2D_DESC
            {
                Width = (uint)width,
                Height = (uint)height,
                MipLevels = 1,
                ArraySize = 1,
                Format = DXGI_FORMAT_B8G8R8A8_UNORM,
                SampleDesc = new DXGI_SAMPLE_DESC { Count = 1, Quality = 0 },
                Usage = D3D11_USAGE_DEFAULT,
                BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                CPUAccessFlags = 0,
                MiscFlags = D3D11_RESOURCE_MISC_SHARED
            };

            hr = GetVtbl<CreateTexture2DFn>(_device, 5)(_device, ref tdesc, IntPtr.Zero, out _texture);
            if (hr < 0)
                throw new InvalidOperationException("CreateTexture2D failed: 0x" + hr.ToString("X8"));

            Guid iidRes = IID_IDXGIResource;
            IntPtr dxgiRes;
            hr = GetVtbl<QueryInterfaceFn>(_texture, 0)(_texture, ref iidRes, out dxgiRes);
            if (hr < 0)
                throw new InvalidOperationException("QI IDXGIResource failed: 0x" + hr.ToString("X8"));
            try
            {
                hr = GetVtbl<GetSharedHandleFn>(dxgiRes, 8)(dxgiRes, out _sharedHandle);
                if (hr < 0)
                    throw new InvalidOperationException("GetSharedHandle failed: 0x" + hr.ToString("X8"));
            }
            finally
            {
                SafeRelease(ref dxgiRes);
            }

            Console.WriteLine(string.Format("[Bridge] Shared D3D11 texture {0}x{1} BGRA8 created: handle=0x{2:X}",
                width, height, _sharedHandle.ToInt64()));
            // Upload one initial frame and flush once; live pixels are fed directly on the Linux side
            // so two processes never race on the same DXVK VkImage without KeyedMutex.
            int stride = Width * 4;
            byte[] pixels = new byte[stride * Height];
            DrawTestPattern(pixels, Width, Height, 0);
            GCHandle pin = GCHandle.Alloc(pixels, GCHandleType.Pinned);
            try
            {
                GetVtbl<UpdateSubresourceFn>(_context, 48)(_context, _texture, 0, IntPtr.Zero, pin.AddrOfPinnedObject(), (uint)stride, 0);
                GetVtbl<FlushFn>(_context, 111)(_context);
            }
            finally { pin.Free(); }

            D3D11_QUERY_DESC qd = new D3D11_QUERY_DESC { Query = 0 /* D3D11_QUERY_EVENT */, MiscFlags = 0 };
            if (GetVtbl<CreateQueryFn>(_device, 24)(_device, ref qd, out _eventQuery) < 0)
            {
                _eventQuery = IntPtr.Zero;
            }
        }

        public void SetPaused(bool paused) { _paused = paused; }

        public IntPtr OpenSharedTexture(IntPtr sharedHandle, out int width, out int height)
        {
            width = 0; height = 0;
            if (_device == IntPtr.Zero || sharedHandle == IntPtr.Zero) return IntPtr.Zero;
            Guid iid = IID_ID3D11Texture2D;
            IntPtr tex;
            int hr = GetVtbl<OpenSharedResourceFn>(_device, 28)(_device, sharedHandle, ref iid, out tex);
            if (hr < 0 || tex == IntPtr.Zero)
            {
                Console.WriteLine(string.Format("[Bridge] OpenSharedResource(0x{0:X}) failed: 0x{1:X8}", sharedHandle.ToInt64(), hr));
                return IntPtr.Zero;
            }
            D3D11_TEXTURE2D_DESC desc;
            GetVtbl<GetTexture2DDescFn>(tex, 10)(tex, out desc);
            width = (int)desc.Width;
            height = (int)desc.Height;
            return tex;
        }

        public void UploadTexture(IntPtr tex, IntPtr srcPtr, uint rowPitch)
        {
            if (_context == IntPtr.Zero || tex == IntPtr.Zero || srcPtr == IntPtr.Zero) return;
            GetVtbl<UpdateSubresourceFn>(_context, 48)(_context, tex, 0, IntPtr.Zero, srcPtr, rowPitch, 0);
        }

        public void FlushContext()
        {
            if (_context != IntPtr.Zero) GetVtbl<FlushFn>(_context, 111)(_context);
        }

        public unsafe void FinishGpu()
        {
            if (_context == IntPtr.Zero) return;
            if (_eventQuery == IntPtr.Zero)
            {
                GetVtbl<FlushFn>(_context, 111)(_context);
                return;
            }
            GetVtbl<EndFn>(_context, 28)(_context, _eventQuery);
            GetVtbl<FlushFn>(_context, 111)(_context);
            GetDataFn getData = GetVtbl<GetDataFn>(_context, 29);
            uint done = 0;
            long deadline = Stopwatch.GetTimestamp() + (Stopwatch.Frequency * 20) / 1000;
            while (getData(_context, _eventQuery, (IntPtr)(&done), 4, 0) != 0)
            {
                if (Stopwatch.GetTimestamp() >= deadline) break;
                Thread.SpinWait(50);
            }
        }

        public IntPtr OpenSharedKeyedMutex(IntPtr sharedHandle, out IntPtr outTex)
        {
            outTex = IntPtr.Zero;
            if (_device == IntPtr.Zero || sharedHandle == IntPtr.Zero) return IntPtr.Zero;
            Guid iidTex = IID_ID3D11Texture2D;
            IntPtr tex;
            int hr = GetVtbl<OpenSharedResourceFn>(_device, 28)(_device, sharedHandle, ref iidTex, out tex);
            if (hr < 0 || tex == IntPtr.Zero) return IntPtr.Zero;
            Guid iidKm = IID_IDXGIKeyedMutex;
            IntPtr km;
            hr = GetVtbl<QueryInterfaceFn>(tex, 0)(tex, ref iidKm, out km);
            if (hr < 0 || km == IntPtr.Zero)
            {
                SafeRelease(ref tex);
                return IntPtr.Zero;
            }
            outTex = tex;
            return km;
        }

        public bool AcquireKeyedMutex(IntPtr km, ulong key, uint timeoutMs)
        {
            if (km == IntPtr.Zero) return false;
            return GetVtbl<AcquireSyncFn>(km, 8)(km, key, timeoutMs) == 0;
        }

        public void ReleaseKeyedMutex(IntPtr km, ulong key)
        {
            if (km != IntPtr.Zero) GetVtbl<ReleaseSyncFn>(km, 9)(km, key);
        }

        public static void ReleaseTexture(ref IntPtr tex) { SafeRelease(ref tex); }

        private void StartPump()
        {
            _running = true;
            _pumpThread = new Thread(PumpLoop);
            _pumpThread.IsBackground = true;
            _pumpThread.Name = "FramePump";
            _pumpThread.Start();
        }

        private void PumpLoop()
        {
            int stride = Width * 4;
            byte[] pixels = new byte[stride * Height];
            GCHandle pin = GCHandle.Alloc(pixels, GCHandleType.Pinned);
            IntPtr ptr = pin.AddrOfPinnedObject();
            UpdateSubresourceFn updateSubres = GetVtbl<UpdateSubresourceFn>(_context, 48);
            FlushFn flush = GetVtbl<FlushFn>(_context, 111);
            AcquireSyncFn acquireSync = GetVtbl<AcquireSyncFn>(_keyedMutex, 8);
            ReleaseSyncFn releaseSync = GetVtbl<ReleaseSyncFn>(_keyedMutex, 9);

            int frame = 0;
            try
            {
                while (_running)
                {
                    if (!_paused)
                    {
                        DrawTestPattern(pixels, Width, Height, frame++);
                        if (acquireSync(_keyedMutex, 0, 500) == 0)
                        {
                            try
                            {
                                updateSubres(_context, _texture, 0, IntPtr.Zero, ptr, (uint)stride, 0);
                                flush(_context);
                            }
                            finally
                            {
                                releaseSync(_keyedMutex, 0);
                            }
                        }
                    }
                    Thread.Sleep(16);
                }
            }
            catch (Exception ex)
            {
                Console.Error.WriteLine("[Bridge] FramePump error: " + ex);
            }
            finally
            {
                pin.Free();
            }
        }

        private static void DrawTestPattern(byte[] bgra, int w, int h, int frame)
        {
            int barX = (frame * 8) % w;
            for (int y = 0; y < h; y++)
            {
                int row = y * w * 4;
                byte g = (byte)((y * 255) / h);
                bool hGrid = (y % 120) < 2;
                for (int x = 0; x < w; x++)
                {
                    int p = row + x * 4;
                    bool bar = Math.Abs(x - barX) < 24;
                    bool vGrid = (x % 120) < 2;
                    if (bar)
                    {
                        bgra[p] = 255; bgra[p + 1] = 255; bgra[p + 2] = 255; bgra[p + 3] = 255;
                    }
                    else if (hGrid || vGrid)
                    {
                        bgra[p] = 80; bgra[p + 1] = 220; bgra[p + 2] = 255; bgra[p + 3] = 255;
                    }
                    else
                    {
                        bgra[p] = (byte)((x * 255) / w);
                        bgra[p + 1] = g;
                        bgra[p + 2] = 40;
                        bgra[p + 3] = 255;
                    }
                }
            }
        }

        public void Dispose()
        {
            _running = false;
            if (_pumpThread != null) _pumpThread.Join(1000);
            SafeRelease(ref _keyedMutex);
            SafeRelease(ref _texture);
            SafeRelease(ref _context);
            SafeRelease(ref _device);
        }
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct PointerInput
    {
        public byte Active;
        public byte Touching;
        public byte LeftButton;
        public byte RightButton;
        public byte MiddleButton;
        public short X;
        public short Y;
    }

    [StructLayout(LayoutKind.Explicit)]
    internal struct KeySlot
    {
        [FieldOffset(0)] public ushort Scancode;
        [FieldOffset(2)] public byte State;
    }

    [StructLayout(LayoutKind.Explicit, Size = 24)]
    internal struct DirectKeyboardState
    {
        [FieldOffset(0)]  public KeySlot K0;
        [FieldOffset(3)]  public KeySlot K1;
        [FieldOffset(6)]  public KeySlot K2;
        [FieldOffset(9)]  public KeySlot K3;
        [FieldOffset(12)] public KeySlot K4;
        [FieldOffset(15)] public KeySlot K5;
        [FieldOffset(18)] public KeySlot K6;
        [FieldOffset(21)] public KeySlot K7;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct DirectMouseState
    {
        public byte Active;
        public byte Left;
        public byte Middle;
        public byte Right;
        public byte X1;
        public byte X2;
        public float X;
        public float Y;
        public sbyte WheelX;
        public sbyte WheelY;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct GamepadState
    {
        public short Buttons;
        public byte LeftTrigger;
        public byte RightTrigger;
        public short LeftThumbX;
        public short LeftThumbY;
        public short RightThumbX;
        public short RightThumbY;
        public byte Valid;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct ControllerState
    {
        public short Buttons;
        public short Touches;
        public byte LeftTrigger;
        public byte RightTrigger;
        public byte LeftGrip;
        public byte RightGrip;
        public short LeftThumbX;
        public short LeftThumbY;
        public short RightThumbX;
        public short RightThumbY;
        public byte Reserved;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct InputPayload
    {
        public PointerInput LeftPointer;
        public PointerInput RightPointer;
        public DirectKeyboardState Keyboard;
        public DirectMouseState Mouse;
        public GamepadState Gamepad;
        public ControllerState Controller;
        public byte GamepadModel;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct FeedbackState
    {
        public byte LeftMotor;
        public byte RightMotor;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct InputSharedState
    {
        public InputPayload Input;
        public FeedbackState Feedback;
        public bool DesktopLocked;
    }

    /* ---- OculusStreamer ("VirtualDesktop.Oculus.DriverData") 520-byte shared memory layout ---- */
    [StructLayout(LayoutKind.Sequential)]
    internal struct OculusQuat { public float X, Y, Z, W; }

    [StructLayout(LayoutKind.Sequential)]
    internal struct OculusVec3 { public float X, Y, Z; }

    [StructLayout(LayoutKind.Sequential)]
    internal struct OculusFovPort { public float UpTan, DownTan, LeftTan, RightTan; }

    [StructLayout(LayoutKind.Sequential)]
    internal struct OculusSize2 { public int Width, Height; }

    [StructLayout(LayoutKind.Sequential)]
    internal struct OculusHmdPose
    {
        public OculusQuat Orientation;
        public OculusVec3 Position;
        public OculusVec3 Velocity;
        public OculusVec3 AngularVelocity;
        public byte Status;
        public byte Flags;
        public sbyte Battery;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct OculusHandPose
    {
        public OculusQuat Orientation;
        public OculusVec3 Position;
        public OculusVec3 Velocity;
        public OculusVec3 AngularVelocity;
        public OculusVec3 Extra;
        public byte Status;
        public sbyte Battery;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct OculusTrackingData
    {
        public OculusHmdPose Hmd;
        public OculusHandPose LeftHand;
        public OculusHandPose RightHand;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct OculusFrameExtra
    {
        public byte B0, B1, B2;
        public float F0, F1, F2, F3, F4, F5, F6, F7, F8, F9, F10, F11, F12, F13;
        public OculusFovPort Fov0;
        public OculusFovPort Fov1;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct OculusEyeFeedback
    {
        public float HapticAmplitude;
        public int FoveaX;
        public int FoveaY;
    }

    [StructLayout(LayoutKind.Sequential)]
    internal struct OculusDriverData
    {
        public ControllerState Controller;
        public OculusTrackingData Tracking;
        public float RefreshOrLatency0;
        public float Latency1;
        public float VRFramerate;
        public float IPD;
        public byte LeftHanded;
        public int Int0;
        public byte Bool1;
        public int FrameIndex;
        public long PoseTimestamp;
        public int PresentFrameIndex;
        public long PresentPoseTimestamp;
        public float RenderTimeMs;
        public OculusFrameExtra FrameExtra;
        public OculusEyeFeedback LeftFeedback;
        public OculusEyeFeedback RightFeedback;
        public int Operation;       /* 1=SteamVR addon, 2=Start VR, 3=End VR */
        public int HmdModel;
        public OculusFovPort FovLeft;
        public OculusFovPort FovRight;
        public int GraphicsQuality;
        public int StartPid;
        public long AdapterLuid;
        public IntPtr Eye0Handle;
        public IntPtr Eye1Handle;
        public IntPtr SyncHandle;
        public int EndPid;
        public byte UseSpacewarp;
        public int Int5;
        public byte Bool3;
        public byte Bool4;
        public OculusSize2 RenderSize;
        public int Features;
        public byte Bool5;
        public byte Bool6;
        public byte Bool7;
        public float Float5;
        public float Float6;
        public float Float7;
        public byte IsVrActive;
    }

    /* Matches bridge/libVirtualDesktopAMF/vr_shm.h VdVrShmHeader byte-for-byte */
    [StructLayout(LayoutKind.Sequential)]
    internal unsafe struct VdVrShmHeader
    {
        public uint magic;
        public uint version;
        public uint vr_requested;
        public uint vr_active;

        public int eye_width;
        public int eye_height;
        public float refresh_rate;
        public float ipd;
        public fixed float fov_left[4];
        public fixed float fov_right[4];

        public ulong pose_seq;
        public int frame_index;
        public int pad0;
        public long pose_timestamp;

        public fixed float hmd_quat[4];
        public fixed float hmd_pos[3];
        public fixed float hmd_vel[3];
        public fixed float hmd_angvel[3];
        public uint hmd_valid;

        public fixed float hand_quat[8];
        public fixed float hand_pos[6];
        public fixed float hand_vel[6];
        public fixed float hand_angvel[6];
        public fixed uint hand_valid[2];

        public short ctrl_buttons;
        public short ctrl_touches;
        public byte left_trigger;
        public byte right_trigger;
        public byte left_grip;
        public byte right_grip;
        public short left_thumb_x;
        public short left_thumb_y;
        public short right_thumb_x;
        public short right_thumb_y;

        public ulong present_seq;
        public ulong rendered_seq;
        public int present_frame_index;
        public int submit_format;
        public long present_pose_timestamp;
        public int submit_w;
        public int submit_h;
        public int submit_stride;
        public int pad1;
        public fixed uint eye_offset[2];
        public fixed float haptic_amp[2];
        public float floor_height;
        public int hmd_model;
        public ulong uploaded_seq;
        public fixed int slot_frame_index[2];
        public fixed long slot_pose_timestamp[2];
        public fixed int slot_w[2];
        public fixed int slot_h[2];
        public fixed int slot_stride[2];
    }

    internal sealed unsafe class OculusVrBridge : IDisposable
    {
        private const string LinuxShmPath = @"Z:\dev\shm\vdlinux-vr.shm";
        private readonly SharedFrameProducer _producer;
        private readonly long _adapterLuid;
        private volatile bool _running;
        private Thread _initThread;
        private Thread _poseThread;
        private Thread _ctrlThread;

        private FileStream _vrFile;
        private MemoryMappedFile _vrMmf;
        private MemoryMappedViewAccessor _vrView;
        private byte* _vrBase;
        private VdVrShmHeader* _vrHdr;
        private long _vrFileLen;

        private IntPtr _eye0Tex;
        private IntPtr _eye1Tex;
        private IntPtr _syncTex;
        private IntPtr _syncKm;
        private int _eyeTexW;
        private int _eyeTexH;
        private Process _vrSentinel;

        private MemoryMappedFile _ocMmf;
        private MemoryMappedViewAccessor _ocView;
        private OculusDriverData* _ocData;

        private EventWaitHandle _evOpStart;
        private EventWaitHandle _evOpEnd;
        private EventWaitHandle _evPose;
        private EventWaitHandle _evPresent;
        private EventWaitHandle _evRendered;

        [DllImport("winmm.dll")]
        private static extern uint timeBeginPeriod(uint uPeriod);

        public OculusVrBridge(SharedFrameProducer producer)
        {
            try { timeBeginPeriod(1); } catch { }
            _producer = producer;
            _adapterLuid = producer.AdapterLuid;
            Console.WriteLine(string.Format("[OculusVrBridge] Struct sizes: OculusDriverData={0} (expect 520), VdVrShmHeader={1} (expect 400)",
                Marshal.SizeOf(typeof(OculusDriverData)), Marshal.SizeOf(typeof(VdVrShmHeader))));
            _running = true;
            _initThread = new Thread(InitAndRun);
            _initThread.IsBackground = true;
            _initThread.Name = "OculusVrBridge Init";
            _initThread.Start();
        }

        private void InitAndRun()
        {
            bool loggedVrErr = false;
            bool loggedOcErr = false;
            while (_running)
            {
                if (_vrHdr == null)
                {
                    try
                    {
                        if (File.Exists(LinuxShmPath) && new FileInfo(LinuxShmPath).Length >= 4096)
                        {
                            _vrFileLen = new FileInfo(LinuxShmPath).Length;
                            _vrFile = new FileStream(LinuxShmPath, FileMode.Open, FileAccess.ReadWrite, FileShare.ReadWrite);
                            _vrMmf = MemoryMappedFile.CreateFromFile(_vrFile, null, 0, MemoryMappedFileAccess.ReadWrite, null, HandleInheritability.None, false);
                            _vrView = _vrMmf.CreateViewAccessor(0, 0, MemoryMappedFileAccess.ReadWrite);
                            byte* p = null;
                            _vrView.SafeMemoryMappedViewHandle.AcquirePointer(ref p);
                            _vrBase = p;
                            _vrHdr = (VdVrShmHeader*)p;
                            Console.WriteLine(string.Format("[OculusVrBridge] Mapped {0} ({1} MB, magic=0x{2:X8})",
                                LinuxShmPath, _vrFileLen / (1024 * 1024), _vrHdr->magic));
                        }
                    }
                    catch (Exception ex)
                    {
                        if (!loggedVrErr) { loggedVrErr = true; Console.WriteLine("[OculusVrBridge] VR shm map err: " + ex.Message); }
                        CloseVrShm();
                    }
                }

                if (_ocData == null)
                {
                    try
                    {
                        MemoryMappedFile mmf = MemoryMappedFile.OpenExisting("VirtualDesktop.Oculus.DriverData", MemoryMappedFileRights.ReadWrite);
                        EventWaitHandle e1 = EventWaitHandle.OpenExisting("VirtualDesktop.Oculus.OperationStartEvent");
                        EventWaitHandle e2 = EventWaitHandle.OpenExisting("VirtualDesktop.Oculus.OperationEndEvent");
                        EventWaitHandle e3 = EventWaitHandle.OpenExisting("VirtualDesktop.Oculus.PoseUpdatedEvent");
                        EventWaitHandle e4 = EventWaitHandle.OpenExisting("VirtualDesktop.Oculus.PresentEvent");
                        EventWaitHandle e5 = EventWaitHandle.OpenExisting("VirtualDesktop.Oculus.RenderedEvent");

                        MemoryMappedViewAccessor view = mmf.CreateViewAccessor(0, Marshal.SizeOf(typeof(OculusDriverData)));
                        byte* p = null;
                        view.SafeMemoryMappedViewHandle.AcquirePointer(ref p);

                        _ocMmf = mmf;
                        _ocView = view;
                        _ocData = (OculusDriverData*)p;
                        _evOpStart = e1;
                        _evOpEnd = e2;
                        _evPose = e3;
                        _evPresent = e4;
                        _evRendered = e5;
                        Console.WriteLine("[OculusVrBridge] Connected to VirtualDesktop.Oculus.DriverData + 5 events!");
                    }
                    catch (Exception ex)
                    {
                        if (!loggedOcErr) { loggedOcErr = true; Console.WriteLine("[OculusVrBridge] Waiting for Streamer Oculus IPC (" + ex.Message + ")"); }
                    }
                }

                if (_vrHdr != null && _ocData != null)
                {
                    _poseThread = new Thread(PoseLoop);
                    _poseThread.IsBackground = true;
                    _poseThread.Name = "OculusVrBridge Pose";
                    _poseThread.Start();

                    _ctrlThread = new Thread(ControlLoop);
                    _ctrlThread.IsBackground = true;
                    _ctrlThread.Name = "OculusVrBridge Control";
                    _ctrlThread.Start();
                    return;
                }
                Thread.Sleep(250);
            }
        }

        private void CopyStaticGeometry()
        {
            OculusDriverData* oc = _ocData;
            VdVrShmHeader* vr = _vrHdr;
            if (oc == null || vr == null) return;

            if (oc->VRFramerate > 10f) vr->refresh_rate = oc->VRFramerate;
            else if (vr->refresh_rate < 10f) vr->refresh_rate = 90f;

            if (oc->IPD > 0.04f && oc->IPD < 0.09f) vr->ipd = oc->IPD;
            else if (vr->ipd < 0.04f) vr->ipd = 0.063f;

            vr->floor_height = oc->RefreshOrLatency0;
            if (oc->HmdModel > 0) vr->hmd_model = oc->HmdModel;

            if (oc->FovLeft.UpTan > 0.1f)
            {
                vr->fov_left[0] = oc->FovLeft.UpTan;
                vr->fov_left[1] = oc->FovLeft.DownTan;
                vr->fov_left[2] = oc->FovLeft.LeftTan;
                vr->fov_left[3] = oc->FovLeft.RightTan;
            }
            if (oc->FovRight.UpTan > 0.1f)
            {
                vr->fov_right[0] = oc->FovRight.UpTan;
                vr->fov_right[1] = oc->FovRight.DownTan;
                vr->fov_right[2] = oc->FovRight.LeftTan;
                vr->fov_right[3] = oc->FovRight.RightTan;
            }
        }

        private void PoseLoop()
        {
            ulong logCount = 0;
            while (_running)
            {
                bool signaled = false;
                try { signaled = _evPose.WaitOne(200); } catch { break; }
                if (!_running) break;

                OculusDriverData* oc = _ocData;
                VdVrShmHeader* vr = _vrHdr;
                if (oc == null || vr == null) continue;

                CopyStaticGeometry();
                if (!signaled) continue;

                /* Seqlock: make pose_seq odd while writing so driver_vdlinux never reads a torn quaternion */
                vr->pose_seq++;
                Thread.MemoryBarrier();

                vr->frame_index = oc->FrameIndex;
                vr->pose_timestamp = oc->PoseTimestamp;

                OculusHmdPose h = oc->Tracking.Hmd;
                vr->hmd_quat[0] = h.Orientation.X;
                vr->hmd_quat[1] = h.Orientation.Y;
                vr->hmd_quat[2] = h.Orientation.Z;
                vr->hmd_quat[3] = h.Orientation.W;
                vr->hmd_pos[0] = h.Position.X;
                vr->hmd_pos[1] = h.Position.Y;
                vr->hmd_pos[2] = h.Position.Z;
                vr->hmd_vel[0] = h.Velocity.X;
                vr->hmd_vel[1] = h.Velocity.Y;
                vr->hmd_vel[2] = h.Velocity.Z;
                vr->hmd_angvel[0] = h.AngularVelocity.X;
                vr->hmd_angvel[1] = h.AngularVelocity.Y;
                vr->hmd_angvel[2] = h.AngularVelocity.Z;
                vr->hmd_valid = h.Status;

                OculusHandPose lh = oc->Tracking.LeftHand;
                vr->hand_quat[0] = lh.Orientation.X;
                vr->hand_quat[1] = lh.Orientation.Y;
                vr->hand_quat[2] = lh.Orientation.Z;
                vr->hand_quat[3] = lh.Orientation.W;
                vr->hand_pos[0] = lh.Position.X;
                vr->hand_pos[1] = lh.Position.Y;
                vr->hand_pos[2] = lh.Position.Z;
                vr->hand_vel[0] = lh.Velocity.X;
                vr->hand_vel[1] = lh.Velocity.Y;
                vr->hand_vel[2] = lh.Velocity.Z;
                vr->hand_angvel[0] = lh.AngularVelocity.X;
                vr->hand_angvel[1] = lh.AngularVelocity.Y;
                vr->hand_angvel[2] = lh.AngularVelocity.Z;
                vr->hand_valid[0] = lh.Status;

                OculusHandPose rh = oc->Tracking.RightHand;
                vr->hand_quat[4] = rh.Orientation.X;
                vr->hand_quat[5] = rh.Orientation.Y;
                vr->hand_quat[6] = rh.Orientation.Z;
                vr->hand_quat[7] = rh.Orientation.W;
                vr->hand_pos[3] = rh.Position.X;
                vr->hand_pos[4] = rh.Position.Y;
                vr->hand_pos[5] = rh.Position.Z;
                vr->hand_vel[3] = rh.Velocity.X;
                vr->hand_vel[4] = rh.Velocity.Y;
                vr->hand_vel[5] = rh.Velocity.Z;
                vr->hand_angvel[3] = rh.AngularVelocity.X;
                vr->hand_angvel[4] = rh.AngularVelocity.Y;
                vr->hand_angvel[5] = rh.AngularVelocity.Z;
                vr->hand_valid[1] = rh.Status;

                ControllerState cs = oc->Controller;
                vr->ctrl_buttons = cs.Buttons;
                vr->ctrl_touches = cs.Touches;
                vr->left_trigger = cs.LeftTrigger;
                vr->right_trigger = cs.RightTrigger;
                vr->left_grip = cs.LeftGrip;
                vr->right_grip = cs.RightGrip;
                vr->left_thumb_x = cs.LeftThumbX;
                vr->left_thumb_y = cs.LeftThumbY;
                vr->right_thumb_x = cs.RightThumbX;
                vr->right_thumb_y = cs.RightThumbY;

                Thread.MemoryBarrier();
                vr->pose_seq++; /* Even again = consistent snapshot */
                logCount++;
                if (logCount == 1 || (logCount % 900) == 0)
                {
                    Console.WriteLine(string.Format("[OculusVrBridge] Pose #{0}: frame={1} hmdValid={2} pos=({3:F2},{4:F2},{5:F2}) quat=({6:F2},{7:F2},{8:F2},{9:F2}) hz={10:F0} ipd={11:F4} eyeH={12:F3}",
                        logCount, oc->FrameIndex, h.Status, h.Position.X, h.Position.Y, h.Position.Z,
                        h.Orientation.X, h.Orientation.Y, h.Orientation.Z, h.Orientation.W, vr->refresh_rate, vr->ipd, vr->floor_height));
                }
            }
        }

        private void ControlLoop()
        {
            bool active = false;
            ulong lastPresent = 0;
            int activePid = Process.GetCurrentProcess().Id;
            ulong presentedCount = 0;
            int idleSpins = 0;

            while (_running)
            {
                OculusDriverData* oc = _ocData;
                VdVrShmHeader* vr = _vrHdr;
                if (oc == null || vr == null) { Thread.Sleep(50); continue; }

                bool req = vr->vr_requested != 0;
                if (req && !active)
                {
                    activePid = SpawnVrSentinel();
                    Console.WriteLine(string.Format("[OculusVrBridge] Starting VR session (pid={0}, luid=0x{1:X})...", activePid, _adapterLuid));
                    CopyStaticGeometry();
                    oc->Operation = 2; /* Start VR */
                    oc->StartPid = activePid;
                    oc->AdapterLuid = _adapterLuid;
                    oc->Bool3 = 0;
                    oc->Bool4 = 0;
                    if (vr->submit_w > 0 && vr->submit_h > 0)
                    {
                        oc->RenderSize.Width = vr->submit_w;
                        oc->RenderSize.Height = vr->submit_h;
                    }
                    _evOpEnd.Reset();
                    _evOpStart.Set();
                    bool ok = _evOpEnd.WaitOne(5000);
                    CopyStaticGeometry();
                    SharedFrameProducer.ReleaseTexture(ref _eye0Tex);
                    SharedFrameProducer.ReleaseTexture(ref _eye1Tex);
                    SharedFrameProducer.ReleaseTexture(ref _syncKm);
                    SharedFrameProducer.ReleaseTexture(ref _syncTex);
                    _eyeTexW = 0; _eyeTexH = 0;
                    if (oc->Eye0Handle != IntPtr.Zero && oc->Eye1Handle != IntPtr.Zero)
                    {
                        int w0, h0, w1, h1;
                        _eye0Tex = _producer.OpenSharedTexture(oc->Eye0Handle, out w0, out h0);
                        _eye1Tex = _producer.OpenSharedTexture(oc->Eye1Handle, out w1, out h1);
                        if (oc->SyncHandle != IntPtr.Zero)
                        {
                            _syncKm = _producer.OpenSharedKeyedMutex(oc->SyncHandle, out _syncTex);
                        }
                        if (_eye0Tex != IntPtr.Zero && _eye1Tex != IntPtr.Zero && w0 > 0 && h0 > 0)
                        {
                            _eyeTexW = w0;
                            _eyeTexH = h0;
                            vr->eye_width = w0;
                            vr->eye_height = h0;
                        }
                    }
                    active = true;
                    lastPresent = vr->present_seq;
                    vr->vr_active = 1;
                    Console.WriteLine(string.Format("[OculusVrBridge] VR session started (opEnd={0}, eye0=0x{1:X}, eye1=0x{2:X}, syncKm={3}, tex={4}x{5}, hz={6:F0})",
                        ok, oc->Eye0Handle.ToInt64(), oc->Eye1Handle.ToInt64(), _syncKm != IntPtr.Zero, _eyeTexW, _eyeTexH, vr->refresh_rate));
                }
                else if (!req && active)
                {
                    Console.WriteLine("[OculusVrBridge] Ending VR session...");
                    vr->vr_active = 0;
                    SharedFrameProducer.ReleaseTexture(ref _eye0Tex);
                    SharedFrameProducer.ReleaseTexture(ref _eye1Tex);
                    SharedFrameProducer.ReleaseTexture(ref _syncKm);
                    SharedFrameProducer.ReleaseTexture(ref _syncTex);
                    _eyeTexW = 0; _eyeTexH = 0;
                    oc->Operation = 3; /* End VR */
                    oc->EndPid = activePid;
                    _evOpStart.Set();
                    KillVrSentinel();
                    active = false;
                }

                if (active)
                {
                    ulong curPresent = vr->present_seq;
                    if (curPresent != lastPresent)
                    {
                        lastPresent = curPresent;
                        int slot = (int)((curPresent - 1UL) & 1UL);
                        int sw = vr->slot_w[slot];
                        int sh = vr->slot_h[slot];
                        int sstride = vr->slot_stride[slot];
                        int fidx = vr->slot_frame_index[slot];
                        long pts = vr->slot_pose_timestamp[slot];
                        uint off0 = (slot != 0) ? 81924096u : 4096u;
                        uint off1 = (slot != 0) ? 122884096u : 40964096u;
                        long t0 = Stopwatch.GetTimestamp();
                        long tUp = t0;
                        if (_eye0Tex != IntPtr.Zero && _eye1Tex != IntPtr.Zero &&
                            sw == _eyeTexW && sh == _eyeTexH && sstride > 0 &&
                            (long)off0 + (long)sstride * sh <= _vrFileLen &&
                            (long)off1 + (long)sstride * sh <= _vrFileLen)
                        {
                            bool kmLocked = (_syncKm != IntPtr.Zero) && _producer.AcquireKeyedMutex(_syncKm, 0, 50);
                            _producer.UploadTexture(_eye0Tex, (IntPtr)(_vrBase + off0), (uint)sstride);
                            _producer.UploadTexture(_eye1Tex, (IntPtr)(_vrBase + off1), (uint)sstride);
                            tUp = Stopwatch.GetTimestamp();
                            _producer.FinishGpu();
                            if (kmLocked) _producer.ReleaseKeyedMutex(_syncKm, 0);
                        }
                        long t1 = Stopwatch.GetTimestamp();
                        /* Release this slot back to driver_vdlinux immediately before encoding finishes */
                        Thread.MemoryBarrier();
                        vr->uploaded_seq = curPresent;

                        if (fidx < 0) fidx = oc->FrameIndex;
                        if (pts == 0) pts = oc->PoseTimestamp;

                        oc->PresentFrameIndex = fidx;
                        oc->PresentPoseTimestamp = pts;
                        oc->RenderTimeMs = 4.0f;
                        oc->LeftFeedback.HapticAmplitude = vr->haptic_amp[0];
                        oc->RightFeedback.HapticAmplitude = vr->haptic_amp[1];
                        if (vr->submit_w > 0 && vr->submit_h > 0)
                        {
                            oc->RenderSize.Width = vr->submit_w;
                            oc->RenderSize.Height = vr->submit_h;
                        }
                        Thread.MemoryBarrier();
                        _evPresent.Set();
                        _evRendered.WaitOne(100);
                        long t2 = Stopwatch.GetTimestamp();
                        vr->rendered_seq = curPresent;
                        presentedCount++;
                        if (presentedCount <= 3 || (presentedCount % 300) == 0)
                        {
                            double upMs = (tUp - t0) * 1000.0 / Stopwatch.Frequency;
                            double gpuMs = (t1 - tUp) * 1000.0 / Stopwatch.Frequency;
                            double renMs = (t2 - t1) * 1000.0 / Stopwatch.Frequency;
                            Console.WriteLine(string.Format("[OculusVrBridge] Presented VR frame #{0} (frameIdx={1}, {2}x{3}, up={4:F2}ms, gpu={5:F2}ms, ren={6:F2}ms)",
                                presentedCount, fidx, sw, sh, upMs, gpuMs, renMs));
                        }
                        idleSpins = 0;
                    }
                    else
                    {
                        if (idleSpins < 200)
                        {
                            Thread.SpinWait(100);
                            idleSpins++;
                        }
                        else
                        {
                            Thread.Sleep(1);
                        }
                    }
                }
                else
                {
                    Thread.Sleep(20);
                }
            }
        }

        private int SpawnVrSentinel()
        {
            KillVrSentinel();
            try
            {
                string exe = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "VdLinuxSteamOpen.exe");
                if (File.Exists(exe))
                {
                    ProcessStartInfo psi = new ProcessStartInfo(exe, "--vr-sentinel");
                    psi.UseShellExecute = false;
                    psi.CreateNoWindow = true;
                    _vrSentinel = Process.Start(psi);
                    if (_vrSentinel != null) return _vrSentinel.Id;
                }
            }
            catch { }
            return Process.GetCurrentProcess().Id;
        }

        private void KillVrSentinel()
        {
            if (_vrSentinel != null)
            {
                try { if (!_vrSentinel.HasExited) _vrSentinel.Kill(); } catch { }
                try { _vrSentinel.Dispose(); } catch { }
                _vrSentinel = null;
            }
        }

        private void CloseVrShm()
        {
            KillVrSentinel();
            SharedFrameProducer.ReleaseTexture(ref _eye0Tex);
            SharedFrameProducer.ReleaseTexture(ref _eye1Tex);
            SharedFrameProducer.ReleaseTexture(ref _syncKm);
            SharedFrameProducer.ReleaseTexture(ref _syncTex);
            if (_vrView != null)
            {
                if (_vrHdr != null) { _vrView.SafeMemoryMappedViewHandle.ReleasePointer(); _vrHdr = null; _vrBase = null; }
                _vrView.Dispose(); _vrView = null;
            }
            if (_vrMmf != null) { _vrMmf.Dispose(); _vrMmf = null; }
            if (_vrFile != null) { _vrFile.Dispose(); _vrFile = null; }
        }

        public void Dispose()
        {
            _running = false;
            if (_initThread != null) _initThread.Join(500);
            if (_poseThread != null) _poseThread.Join(500);
            if (_ctrlThread != null) _ctrlThread.Join(500);
            if (_ocView != null)
            {
                if (_ocData != null) { _ocView.SafeMemoryMappedViewHandle.ReleasePointer(); _ocData = null; }
                _ocView.Dispose(); _ocView = null;
            }
            if (_ocMmf != null) { _ocMmf.Dispose(); _ocMmf = null; }
            CloseVrShm();
            if (_evOpStart != null) _evOpStart.Dispose();
            if (_evOpEnd != null) _evOpEnd.Dispose();
            if (_evPose != null) _evPose.Dispose();
            if (_evPresent != null) _evPresent.Dispose();
            if (_evRendered != null) _evRendered.Dispose();
        }
    }

    internal sealed class LinuxUdpBridge : IDisposable
    {
        private const uint Magic = 0x5644494Eu;
        private readonly UdpClient _udp;
        private readonly IPEndPoint _ep;
        private readonly byte[] _pkt = new byte[28];

        public LinuxUdpBridge()
        {
            _udp = new UdpClient();
            _udp.Client.ReceiveTimeout = 1500;
            _ep = new IPEndPoint(IPAddress.Loopback, 38899);
        }

        public void Send(uint type, int a, int b, int c, int d, uint u)
        {
            lock (_pkt)
            {
                WriteU32(0, Magic);
                WriteU32(4, type);
                WriteI32(8, a);
                WriteI32(12, b);
                WriteI32(16, c);
                WriteI32(20, d);
                WriteU32(24, u);
                try { _udp.Send(_pkt, _pkt.Length, _ep); } catch { }
            }
        }

        public void SendSync(uint type, int a, int b, int c, int d, uint u)
        {
            lock (_pkt)
            {
                WriteU32(0, Magic);
                WriteU32(4, type);
                WriteI32(8, a);
                WriteI32(12, b);
                WriteI32(16, c);
                WriteI32(20, d);
                WriteU32(24, u);
                try
                {
                    _udp.Send(_pkt, _pkt.Length, _ep);
                    IPEndPoint remote = new IPEndPoint(IPAddress.Any, 0);
                    _udp.Receive(ref remote);
                }
                catch { }
            }
        }

        private void WriteU32(int off, uint v)
        {
            _pkt[off] = (byte)(v & 0xFF);
            _pkt[off + 1] = (byte)((v >> 8) & 0xFF);
            _pkt[off + 2] = (byte)((v >> 16) & 0xFF);
            _pkt[off + 3] = (byte)((v >> 24) & 0xFF);
        }

        private void WriteI32(int off, int v) { WriteU32(off, (uint)v); }

        public void Dispose() { try { _udp.Close(); } catch { } }
    }

    internal sealed unsafe class InputMmfPump : IDisposable
    {
        private readonly LinuxUdpBridge _udp;
        private readonly int _monW;
        private readonly int _monH;
        private MemoryMappedFile _mmf;
        private MemoryMappedViewAccessor _view;
        private byte* _basePtr;
        private Thread _thread;
        private volatile bool _running;
        private readonly HashSet<ushort> _heldKeys = new HashSet<ushort>();
        private int _lastPtrX = -1, _lastPtrY = -1;
        private uint _lastPtrBtns = 0;
        private int _lastAbsMouseX = -1, _lastAbsMouseY = -1;
        private uint _lastMouseBtns = 0;

        public InputMmfPump(LinuxUdpBridge udp, int monW, int monH)
        {
            _udp = udp;
            _monW = monW;
            _monH = monH;
        }

        public void Start()
        {
            if (_running) return;
            int sz = Math.Max(Marshal.SizeOf(typeof(InputSharedState)), 256);
            _mmf = MemoryMappedFile.CreateOrOpen("VirtualDesktop.InputInjection", sz, MemoryMappedFileAccess.ReadWrite);
            _view = _mmf.CreateViewAccessor(0, sz);
            byte* p = null;
            _view.SafeMemoryMappedViewHandle.AcquirePointer(ref p);
            _basePtr = p;
            for (int i = 0; i < sz; i++) _basePtr[i] = 0;

            _running = true;
            _thread = new Thread(PollLoop);
            _thread.IsBackground = true;
            _thread.Name = "VdLinux Input Poll";
            _thread.Start();
            Console.WriteLine("[IInputInjection] Created VirtualDesktop.InputInjection MMF (" + sz + " bytes)");
        }

        public void ReleaseAll()
        {
            if (_basePtr != null)
            {
                InputSharedState* st = (InputSharedState*)_basePtr;
                *st = default(InputSharedState);
            }
            _heldKeys.Clear();
            _lastPtrBtns = 0;
            _udp.Send(7, 0, 0, 0, 0, 0);
        }

        public void Stop()
        {
            if (!_running) return;
            _running = false;
            if (_thread != null) { _thread.Join(500); _thread = null; }
            ReleaseAll();
            if (_view != null)
            {
                if (_basePtr != null)
                {
                    _view.SafeMemoryMappedViewHandle.ReleasePointer();
                    _basePtr = null;
                }
                _view.Dispose();
                _view = null;
            }
            if (_mmf != null) { _mmf.Dispose(); _mmf = null; }
        }

        private void PollLoop()
        {
            HashSet<ushort> curKeys = new HashSet<ushort>();
            List<ushort> toRelease = new List<ushort>();
            while (_running && _basePtr != null)
            {
                InputSharedState* st = (InputSharedState*)_basePtr;
                InputPayload inp = st->Input;

                /* 1. Direct keyboard scancodes (check first so VR keyboard clicks don't trigger stray mouse events). */
                curKeys.Clear();
                CollectKey(curKeys, inp.Keyboard.K0);
                CollectKey(curKeys, inp.Keyboard.K1);
                CollectKey(curKeys, inp.Keyboard.K2);
                CollectKey(curKeys, inp.Keyboard.K3);
                CollectKey(curKeys, inp.Keyboard.K4);
                CollectKey(curKeys, inp.Keyboard.K5);
                CollectKey(curKeys, inp.Keyboard.K6);
                CollectKey(curKeys, inp.Keyboard.K7);

                toRelease.Clear();
                foreach (ushort k in _heldKeys)
                {
                    if (!curKeys.Contains(k)) toRelease.Add(k);
                }
                for (int i = 0; i < toRelease.Count; i++)
                {
                    _heldKeys.Remove(toRelease[i]);
                    _udp.Send(4, 0, 0, 0, 0, toRelease[i]);
                }
                foreach (ushort k in curKeys)
                {
                    if (_heldKeys.Add(k))
                    {
                        _udp.Send(4, 1, 0, 0, 0, k);
                    }
                }

                /* 2. VR Controller laser pointers (prefer whichever is clicking, else right, else left). */
                PointerInput lp = inp.LeftPointer;
                PointerInput rp = inp.RightPointer;
                bool lAct = lp.Active != 0 || lp.Touching != 0;
                bool rAct = rp.Active != 0 || rp.Touching != 0;
                bool lClick = lAct && (lp.LeftButton != 0 || lp.RightButton != 0 || lp.MiddleButton != 0);
                bool rClick = rAct && (rp.LeftButton != 0 || rp.RightButton != 0 || rp.MiddleButton != 0);

                bool hasPtr = false;
                PointerInput active = default(PointerInput);
                if (rClick) { hasPtr = true; active = rp; }
                else if (lClick) { hasPtr = true; active = lp; }
                else if (rAct) { hasPtr = true; active = rp; }
                else if (lAct) { hasPtr = true; active = lp; }

                if (hasPtr)
                {
                    uint btns = 0;
                    if (active.LeftButton != 0) btns |= 1u;
                    if (active.RightButton != 0) btns |= 2u;
                    if (active.MiddleButton != 0) btns |= 4u;
                    if (active.X != _lastPtrX || active.Y != _lastPtrY || btns != _lastPtrBtns)
                    {
                        _lastPtrX = active.X;
                        _lastPtrY = active.Y;
                        _lastPtrBtns = btns;
                        _udp.Send(1, active.X, active.Y, _monW, _monH, btns);
                    }
                }
                else if (_lastPtrBtns != 0)
                {
                    _lastPtrBtns = 0;
                    _udp.Send(1, _lastPtrX, _lastPtrY, _monW, _monH, 0);
                }

                /* 3. Direct mouse wheel & absolute/relative mouse events. */
                if (inp.Mouse.WheelX != 0 || inp.Mouse.WheelY != 0)
                {
                    int sx = inp.Mouse.WheelX;
                    int sy = inp.Mouse.WheelY;
                    st->Input.Mouse.WheelX = 0;
                    st->Input.Mouse.WheelY = 0;
                    _udp.Send(3, sx, sy, 0, 0, 0);
                }
                if (!hasPtr)
                {
                    bool isAbsMouse = inp.Controller.Reserved != 0;
                    if (inp.Mouse.Active != 0)
                    {
                        uint mbtns = 0;
                        if (inp.Mouse.Left != 0) mbtns |= 1u;
                        if (inp.Mouse.Right != 0) mbtns |= 2u;
                        if (inp.Mouse.Middle != 0) mbtns |= 4u;
                        if (inp.Mouse.X1 != 0) mbtns |= 8u;
                        if (inp.Mouse.X2 != 0) mbtns |= 16u;

                        if (isAbsMouse)
                        {
                            int ax = (int)Math.Round(inp.Mouse.X);
                            int ay = (int)Math.Round(inp.Mouse.Y);
                            if (ax != _lastAbsMouseX || ay != _lastAbsMouseY || mbtns != _lastMouseBtns)
                            {
                                _lastAbsMouseX = ax;
                                _lastAbsMouseY = ay;
                                _lastMouseBtns = mbtns;
                                _udp.Send(1, ax, ay, _monW, _monH, mbtns);
                            }
                        }
                        else
                        {
                            int dx = (int)Math.Round(inp.Mouse.X);
                            int dy = (int)Math.Round(inp.Mouse.Y);
                            st->Input.Mouse.X = 0f;
                            st->Input.Mouse.Y = 0f;
                            if (dx != 0 || dy != 0 || mbtns != _lastMouseBtns)
                            {
                                _lastMouseBtns = mbtns;
                                _udp.Send(2, dx, dy, 0, 0, mbtns);
                            }
                        }
                    }
                    else if (_lastMouseBtns != 0)
                    {
                        _lastMouseBtns = 0;
                        _udp.Send(2, 0, 0, 0, 0, 0);
                    }
                }

                Thread.Sleep(4);
            }
        }

        private static void CollectKey(HashSet<ushort> set, KeySlot s)
        {
            if (s.Scancode != 0 && s.State != 0) set.Add(s.Scancode);
        }

        public void Dispose() { Stop(); }
    }

    [ServiceBehavior(InstanceContextMode = InstanceContextMode.Single, ConcurrencyMode = ConcurrencyMode.Multiple)]
    internal sealed class BridgeHost : IServiceManager, IVirtualMonitor, IAudioService, IInputInjection, IMonitorDuplication, IDisposable
    {
        private readonly SharedFrameProducer _producer;
        private readonly MonitorInfo _fallbackMonitor;
        private readonly LinuxUdpBridge _udp;
        private readonly InputMmfPump _inputPump;
        private readonly OculusVrBridge _vrBridge;

        public BridgeHost(SharedFrameProducer producer)
        {
            _producer = producer;
            _udp = new LinuxUdpBridge();
            _inputPump = new InputMmfPump(_udp, producer.Width, producer.Height);
            _vrBridge = new OculusVrBridge(producer);
            _fallbackMonitor = new MonitorInfo
            {
                ContextID = 0,
                ID = "LINUX-DISPLAY-0",
                Name = "Linux Desktop",
                DeviceName = @"\\.\DISPLAY1",
                X = 0,
                Y = 0,
                Width = producer.Width,
                Height = producer.Height,
                DisplayFrequency = 60,
                DpiScale = 1.0f,
                AdapterLuid = producer.AdapterLuid,
                AdapterIndex = 0,
                OutputIndex = 0,
                IsPrimary = true,
                IsPortrait = false,
                OriginalIsPortrait = false,
                IsVirtual = false
            };
        }

        private MonitorInfo[] LoadMonitors()
        {
            try
            {
                string envPath = Environment.GetEnvironmentVariable("VDLINUX_MONITORS_FILE");
                string path = !string.IsNullOrEmpty(envPath)
                    ? (envPath.StartsWith("/") ? "Z:" + envPath.Replace('/', '\\') : envPath)
                    : @"Z:\tmp\vdlinux-monitors.txt";
                if (File.Exists(path))
                {
                    string[] lines = File.ReadAllLines(path);
                    List<MonitorInfo> list = new List<MonitorInfo>();
                    for (int i = 0; i < lines.Length; i++)
                    {
                        string[] parts = lines[i].Trim().Split('|');
                        if (parts.Length < 8) continue;
                        int idx = int.Parse(parts[0]);
                        string name = parts[1];
                        int x = int.Parse(parts[2]);
                        int y = int.Parse(parts[3]);
                        int w = int.Parse(parts[4]);
                        int h = int.Parse(parts[5]);
                        int hz = int.Parse(parts[6]);
                        bool prim = parts[7] == "1";
                        list.Add(new MonitorInfo
                        {
                            ContextID = idx,
                            ID = "LINUX-DISPLAY-" + idx,
                            Name = name,
                            DeviceName = @"\\.\DISPLAY" + (idx + 1),
                            X = x,
                            Y = y,
                            Width = w,
                            Height = h,
                            DisplayFrequency = hz,
                            DpiScale = 1.0f,
                            AdapterLuid = _producer.AdapterLuid,
                            AdapterIndex = 0,
                            OutputIndex = idx,
                            IsPrimary = prim,
                            IsPortrait = h > w,
                            OriginalIsPortrait = h > w,
                            IsVirtual = false
                        });
                    }
                    if (list.Count > 0) return list.ToArray();
                }
            }
            catch (Exception ex)
            {
                Console.WriteLine("[IMonitorDuplication] LoadMonitors error: " + ex.Message);
            }
            return new MonitorInfo[] { _fallbackMonitor };
        }

        public void Connect(int processID) { Console.WriteLine("[IServiceManager] Connect(pid=" + processID + ")"); }
        public void Disconnect(int processID) { Console.WriteLine("[IServiceManager] Disconnect(pid=" + processID + ")"); }
        public void UseRealtimePriority(int processID, bool value) { }
        public void DisableProcessThrottling(int processID, bool increaseGpuPriority) { }
        public void EnableAppInitDlls(bool value) { }
        public void RestoreControllerModels() { }
        public void RestartOVRService() { }
        public bool CreateSymbolicLink(string path, string targetPath) { return false; }
        public bool EnableVirtualPlaybackDevice(bool value) { return true; }
        public void SetOpenXRRuntime(OpenXRRuntime runtime, string baseControllerType, string customControllerType) { }
        public bool FixHostsFile() { return true; }
        public bool InstallNcmDriver() { return false; }
        public bool FixLenovoNetFilter() { return true; }
        public bool DisableHags() { return true; }

        public bool Add() { return false; }
        public bool Remove() { return false; }
        public void AddIfNecessary(int monitorCount) { Console.WriteLine("[IVirtualMonitor] AddIfNecessary(" + monitorCount + ")"); }

        public void SetVirtualAudioDeviceRender(int processId, bool setAsDefault)
        {
            Console.WriteLine("[IAudioService] SetVirtualAudioDeviceRender(pid=" + processId + ", default=" + setAsDefault + ")");
            if (setAsDefault)
            {
                _udp.SendSync(6, 1, 0, 0, 0, 0);
                Thread.Sleep(150);
            }
        }
        public void SetVirtualAudioDeviceCapture(int processId, bool setAsDefault) { }
        public string GetRenderDeviceId() { return null; }
        public void DisableOculusVirtualDevices() { }
        public void RestoreDefaultAudioDeviceRender(int processId)
        {
            Console.WriteLine("[IAudioService] RestoreDefaultAudioDeviceRender(pid=" + processId + ")");
            _udp.Send(6, 0, 0, 0, 0, 0);
        }
        public void RestoreDefaultAudioDeviceCapture(int processId) { }
        public void RestoreDefaultAudioDevices(int processId)
        {
            Console.WriteLine("[IAudioService] RestoreDefaultAudioDevices(pid=" + processId + ")");
            _udp.Send(6, 0, 0, 0, 0, 0);
        }

        public void Connect(bool useTouchInput)
        {
            Console.WriteLine("[IInputInjection] Connect(touch=" + useTouchInput + ")");
            _inputPump.Start();
        }
        public void InjectKeyboardInput(KeyboardInput input)
        {
            byte[] chars = new byte[] { input.Input0, input.Input1, input.Input2, input.Input3, input.Input4, input.Input5, input.Input6, input.Input7 };
            Console.WriteLine("[IInputInjection] InjectKeyboardInput(" + chars[0] + ")");
            for (int i = 0; i < chars.Length; i++)
            {
                if (chars[i] == 0) break;
                _udp.Send(5, 0, 0, 0, 0, chars[i]);
            }
        }
        public void InjectScrollInput(int scrollX, int scrollY)
        {
            if (scrollX != 0 || scrollY != 0) _udp.Send(3, scrollX, scrollY, 0, 0, 0);
        }
        public void UseTouchInput(bool value) { }
        public void UseGamepadEmulation(bool value) { }
        public void ReleaseInput() { _inputPump.ReleaseAll(); }
        public void Disconnect()
        {
            Console.WriteLine("[IInputInjection] Disconnect()");
            _inputPump.Stop();
        }

        public void Dispose()
        {
            _vrBridge.Dispose();
            _inputPump.Dispose();
            _udp.Send(6, 0, 0, 0, 0, 0);
            _udp.Dispose();
        }

        public void BeginSession(int width, int height, int displayFrequency, bool isMauiDevice)
        {
            Console.WriteLine(string.Format("[IMonitorDuplication] BeginSession({0}x{1}@{2})", width, height, displayFrequency));
        }
        public void EndSession() { Console.WriteLine("[IMonitorDuplication] EndSession()"); }
        public MonitorInfo[] GetMonitors()
        {
            MonitorInfo[] mons = LoadMonitors();
            Console.WriteLine("[IMonitorDuplication] GetMonitors() -> " + mons.Length + " monitor(s)");
            return mons;
        }
        public MonitorInfo GetPrimaryMonitor() { return LoadMonitors()[0]; }

        public IntPtr BeginCapture(int contextID, string monitorID, long hmdAdapterLuid, bool drawCursor)
        {
            Console.WriteLine(string.Format("[IMonitorDuplication] BeginCapture(ctx={0}, mon={1}, luid=0x{2:X}, cursor={3}) -> 0x{4:X}",
                contextID, monitorID, hmdAdapterLuid, drawCursor, _producer.SharedHandle.ToInt64()));
            _udp.SendSync(8, contextID, 0, 0, 0, 0);
            _producer.SetPaused(false);
            return _producer.SharedHandle;
        }

        public void EndCapture(int contextID, string monitorID, bool drawCursor)
        {
            Console.WriteLine("[IMonitorDuplication] EndCapture(ctx=" + contextID + ", mon=" + monitorID + ")");
            _producer.SetPaused(true);
        }

        public void SuspendCapture(int contextID, string monitorID) { _producer.SetPaused(true); }
        public void ResumeCapture(int contextID, string monitorID) { _producer.SetPaused(false); }
        public void SetMonitorPortrait(string monitorID, bool portrait, bool permanent) { }
    }

    internal static class Program
    {
        private static int Main(string[] args)
        {
            int width = 1920, height = 1080;
            if (args.Length >= 2)
            {
                int.TryParse(args[0], out width);
                int.TryParse(args[1], out height);
            }

            Console.WriteLine("[VdLinux.WineBridge] Starting WCF service host...");
            using (SharedFrameProducer producer = new SharedFrameProducer(width, height))
            using (BridgeHost singleton = new BridgeHost(producer))
            {
                NetNamedPipeBinding binding = new NetNamedPipeBinding(NetNamedPipeSecurityMode.None);
                binding.ReceiveTimeout = TimeSpan.MaxValue;

                List<ServiceHost> hosts = new List<ServiceHost>();
                try
                {
                    hosts.Add(Open<IServiceManager>(singleton, binding, "net.pipe://localhost/VirtualDesktop/IServiceManager"));
                    hosts.Add(Open<IVirtualMonitor>(singleton, binding, "net.pipe://localhost/VirtualDesktop/IVirtualMonitor"));
                    hosts.Add(Open<IAudioService>(singleton, binding, "net.pipe://localhost/VirtualDesktop/IAudioService"));
                    hosts.Add(Open<IInputInjection>(singleton, binding, "net.pipe://localhost/VirtualDesktop/IInputInjection"));
                    hosts.Add(Open<IMonitorDuplication>(singleton, binding, "net.pipe://localhost/VirtualDesktop/IMonitorDuplication"));

                    Console.WriteLine("[VdLinux.WineBridge] All 5 WCF endpoints listening. Press Ctrl+C to exit.");
                    ManualResetEventSlim exit = new ManualResetEventSlim(false);
                    Console.CancelKeyPress += delegate(object s, ConsoleCancelEventArgs e) { e.Cancel = true; exit.Set(); };
                    exit.Wait();
                    return 0;
                }
                finally
                {
                    foreach (ServiceHost h in hosts)
                    {
                        try { h.Close(); } catch { h.Abort(); }
                    }
                }
            }
        }

        private static ServiceHost Open<TContract>(object singleton, NetNamedPipeBinding binding, string uri)
        {
            ServiceHost host = new ServiceHost(singleton);
            host.AddServiceEndpoint(typeof(TContract), binding, uri);
            host.Open();
            Console.WriteLine("  listening: " + uri);
            return host;
        }
    }
}
