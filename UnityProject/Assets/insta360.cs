using System;
using System.Collections;
using System.Runtime.InteropServices;
using UnityEngine;
using UnityEngine.Rendering;

public class insta360 : MonoBehaviour
{
    public enum OutputFormat { RGBA = 0, NV12 = 1 }
    [SerializeField] private bool enableZeroCopy = true;
    [SerializeField] private OutputFormat outputFormat = OutputFormat.NV12;
    public enum HwBackend { Auto, CUDA, D3D12VA, D3D11VA, Software }
    [SerializeField] private int width = 1280;
    [SerializeField] private int height = 1280;
    [SerializeField] private string videoFilePath;
    public GameObject sphere;
    public Material skyboxMaterial;
    [SerializeField] private HwBackend preferredBackend = HwBackend.Auto;
    [SerializeField] private int videoResolution = 10;
    [SerializeField, Range(1, 2047)] private int videoBitrateMbps = 80;
    [SerializeField] private bool enableVideoSave = false;

#if UNITY_EDITOR_WIN || (UNITY_STANDALONE_WIN && !UNITY_EDITOR)
    [StructLayout(LayoutKind.Sequential)]
    public struct StreamStats
    {
        public ulong packetsReceived, framesDecoded, framesRendered, framesDropped, packetsDropped;
        public int width, height, activeBackend, queuedFrames;
    }

    [UnmanagedFunctionPointer(CallingConvention.StdCall)]
    private delegate void LogCallback(int level, [MarshalAs(UnmanagedType.LPStr)] string message);
    private static readonly LogCallback NativeLog = Log;
    [AOT.MonoPInvokeCallback(typeof(LogCallback))]
    private static void Log(int level, string message)
    {
        if (level >= 3) Debug.LogError(message);
        else if (level == 2) Debug.LogWarning(message);
        else Debug.Log(message);
    }

    [DllImport("RenderingPlugin")] private static extern IntPtr GetRenderEventFunc();
    [DllImport("RenderingPlugin")] private static extern void SetStreamTextureFromUnity(int streamIndex, IntPtr textureHandle, int w, int h);
    [DllImport("RenderingPlugin")] private static extern void SetStreamNV12TexturesFromUnity(int streamIndex, IntPtr yTextureHandle, IntPtr uvTextureHandle, int w, int h);
    [DllImport("RenderingPlugin")] private static extern int SetStreamOutputFormat(int format);
    [DllImport("RenderingPlugin")] private static extern int SetZeroCopyEnabled(int enabled);
    [DllImport("RenderingPlugin")] private static extern int GetZeroCopyEnabled();
    [DllImport("RenderingPlugin")] private static extern int IsZeroCopyActive(int streamIndex);
    [DllImport("RenderingPlugin")] private static extern int GetStreamOutputFormat();
    [DllImport("RenderingPlugin")] private static extern int GetStreamColorInfo(int streamIndex, out int colorSpace, out int fullRange);
    [DllImport("RenderingPlugin")] private static extern int StartStream();
    [DllImport("RenderingPlugin")] private static extern int StartStreamWithConfig(int videoResolution, int videoBitrate, int enableAudio, int usingLrv, int preferredBackend);
    [DllImport("RenderingPlugin")] private static extern void StopStream();
    [DllImport("RenderingPlugin")] private static extern int GetStreamState();
    [DllImport("RenderingPlugin")] private static extern int GetStreamResolution(int streamIndex, out int width, out int height);
    [DllImport("RenderingPlugin")] private static extern int GetActiveDecoderBackend(int streamIndex);
    [DllImport("RenderingPlugin")] private static extern int GetStreamStats(int streamIndex, out StreamStats stats);
    [DllImport("RenderingPlugin")] private static extern void SetLogCallback(LogCallback callback);
    [DllImport("RenderingPlugin")] private static extern void SetVideoFilePath([MarshalAs(UnmanagedType.LPStr)] string path);
    [DllImport("RenderingPlugin")] private static extern void StartSaveVideo();
    [DllImport("RenderingPlugin")] private static extern void StopSaveVideo();

    private Texture2D frontTexture, backTexture, frontUVTexture, backUVTexture;
    private int lastColorSpace = -1, lastFullRange = -1;
    private bool useNV12;
    private bool isCleanedUp = true;

    private void Start()
    {
        SetLogCallback(NativeLog);
        isCleanedUp = false;
        if (SetStreamOutputFormat((int)outputFormat) < 0)
        {
            Debug.LogError("Insta360 output format could not be set.");
            CleanupOnExit();
            return;
        }
        if (SetZeroCopyEnabled(enableZeroCopy ? 1 : 0) < 0)
            Debug.LogWarning("Insta360 zero-copy preference could not be set.");
        useNV12 = outputFormat == OutputFormat.NV12;
        if (skyboxMaterial)
        {
            if (useNV12) skyboxMaterial.EnableKeyword("USE_NV12");
            else skyboxMaterial.DisableKeyword("USE_NV12");
            skyboxMaterial.SetFloat("_UseNV12", useNV12 ? 1 : 0);
        }
        SetTexture(0, ref frontTexture, ref frontUVTexture, width, height);
        SetTexture(1, ref backTexture, ref backUVTexture, width, height);
        SetVideoFilePath(string.IsNullOrEmpty(videoFilePath) ? Application.persistentDataPath + "/" : videoFilePath);
        if (StartStreamWithConfig(videoResolution, checked(videoBitrateMbps * 1024 * 1024), 0, 0, (int)preferredBackend) != 0)
        {
            Debug.LogError("Insta360 stream failed to start.");
            CleanupOnExit();
            return;
        }
        if (enableVideoSave) StartSaveVideo();
        StartCoroutine(CallPluginAtEndOfFrames());
    }

    private void SetTexture(int index, ref Texture2D texture, ref Texture2D uvTexture, int w, int h)
    {
        w = Mathf.Max(1, w);
        h = Mathf.Max(1, h);
        var previous = texture;
        var previousUV = uvTexture;
        texture = CreateTexture(w, h, useNV12 ? TextureFormat.R8 : TextureFormat.RGBA32, useNV12);
        uvTexture = useNV12 ? CreateTexture((w + 1) / 2, (h + 1) / 2, TextureFormat.RG16, true) : null;
        if (skyboxMaterial)
        {
            skyboxMaterial.SetTexture(index == 0 ? "_FrontTex" : "_BackTex", texture);
            if (useNV12 || previousUV)
                skyboxMaterial.SetTexture(index == 0 ? "_FrontUVTex" : "_BackUVTex", uvTexture);
        }
        if (useNV12)
            SetStreamNV12TexturesFromUnity(index, texture.GetNativeTexturePtr(), uvTexture.GetNativeTexturePtr(), w, h);
        else
            SetStreamTextureFromUnity(index, texture.GetNativeTexturePtr(), w, h);
        if (previous) Destroy(previous);
        if (previousUV) Destroy(previousUV);
    }

    private static Texture2D CreateTexture(int w, int h, TextureFormat format, bool linear)
    {
        var texture = new Texture2D(w, h, format, false, linear)
        {
            filterMode = FilterMode.Bilinear,
            wrapMode = TextureWrapMode.Clamp
        };
        texture.Apply(false, false);
        return texture;
    }

    private void Update()
    {
        if (isCleanedUp) return;
        Resize(0, ref frontTexture, ref frontUVTexture);
        Resize(1, ref backTexture, ref backUVTexture);
        if (!useNV12 || !skyboxMaterial) return;
        if (GetStreamColorInfo(0, out int cs, out int fullRange) != 0 &&
            GetStreamColorInfo(1, out cs, out fullRange) != 0) return;
        if (cs == lastColorSpace && fullRange == lastFullRange) return;
        skyboxMaterial.SetFloat("_ColorSpace", cs);
        skyboxMaterial.SetFloat("_FullRange", fullRange);
        lastColorSpace = cs;
        lastFullRange = fullRange;
    }

    private void Resize(int index, ref Texture2D texture, ref Texture2D uvTexture)
    {
        if (GetStreamResolution(index, out int w, out int h) != 0 || w <= 0 || h <= 0 ||
            (texture.width == w && texture.height == h)) return;
        SetTexture(index, ref texture, ref uvTexture, w, h);
        Debug.Log($"Insta360 stream {index}: {w}x{h}, {(HwBackend)GetActiveDecoderBackend(index)}, zeroCopy={IsZeroCopyActive(index) == 1}");
    }

    private IEnumerator CallPluginAtEndOfFrames()
    {
        var api = SystemInfo.graphicsDeviceType;
        if (api != GraphicsDeviceType.Direct3D12 && api != GraphicsDeviceType.Direct3D11) yield break;
        var callback = GetRenderEventFunc();
        var endOfFrame = new WaitForEndOfFrame();
        while (true)
        {
            yield return endOfFrame;
            if (Application.isFocused || Application.runInBackground) GL.IssuePluginEvent(callback, 1);
        }
    }

    private void OnApplicationQuit() => CleanupOnExit();
    private void OnDestroy() => CleanupOnExit();

    private void CleanupOnExit()
    {
        if (isCleanedUp) return;
        isCleanedUp = true;
        StopAllCoroutines();
        SetStreamNV12TexturesFromUnity(0, IntPtr.Zero, IntPtr.Zero, 0, 0);
        SetStreamNV12TexturesFromUnity(1, IntPtr.Zero, IntPtr.Zero, 0, 0);
        SetStreamTextureFromUnity(0, IntPtr.Zero, 0, 0);
        SetStreamTextureFromUnity(1, IntPtr.Zero, 0, 0);
        StopSaveVideo();
        StopStream();
        SetLogCallback(null);
        Destroy(frontTexture);
        Destroy(backTexture);
        Destroy(frontUVTexture);
        Destroy(backUVTexture);
        frontTexture = backTexture = frontUVTexture = backUVTexture = null;
    }
#else
    private void Start() => Debug.LogWarning("Insta360 streaming requires Windows.");
#endif
}
