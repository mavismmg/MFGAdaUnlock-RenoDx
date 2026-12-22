// Compiled against metadata-only contracts. Only this assembly is embedded in the ASI.
// Called from the Unity player's main thread. No game binaries or scene assets are written.
using System;
using System.Collections.Generic;
using System.Reflection;
using System.Runtime.CompilerServices;
using UnityEngine;
using UnityEngine.Rendering;
using UnityEngine.Rendering.RenderGraphModule;
using UnityEngine.Rendering.Universal;
using Object = UnityEngine.Object;

namespace SceneFeed
{
    // A request for URP's own velocity pass. Camera.depthTextureMode alone only requests
    // vectors from the built-in renderer. Never enable TAA, motion blur or a second camera.
    public sealed class MotionRequest : ScriptableRendererFeature
    {
        sealed class Input : ScriptableRenderPass
        {
            public Input()
            {
                renderPassEvent = RenderPassEvent.BeforeRenderingPostProcessing;
                ConfigureInput(ScriptableRenderPassInput.Motion);
            }
            public override void Execute(ScriptableRenderContext context, ref RenderingData data) {}
        }

        // The same for Unity 6's render graph. A pass without RecordRenderGraph is warned about in the player's log every
        // frame. Older versions of URP have other types in that place: this class is only touched where GraphPasses says so.
        sealed class GraphInput : ScriptableRenderPass
        {
            public GraphInput()
            {
                renderPassEvent = RenderPassEvent.BeforeRenderingPostProcessing;
                ConfigureInput(ScriptableRenderPassInput.Motion);
            }
            public override void Execute(ScriptableRenderContext context, ref RenderingData data) {}
            public override void RecordRenderGraph(RenderGraph graph, ContextContainer frame) {}
        }
        static bool GraphPasses()
        {
            foreach (MethodInfo method in typeof(ScriptableRenderPass).GetMethods(
                BindingFlags.Instance | BindingFlags.Public | BindingFlags.DeclaredOnly))
            {
                if (method.Name != "RecordRenderGraph" || !method.IsVirtual) continue;
                ParameterInfo[] takes = method.GetParameters();
                if (takes.Length == 2 && takes[0].ParameterType.FullName == "UnityEngine.Rendering.RenderGraphModule.RenderGraph"
                    && takes[1].ParameterType.FullName == "UnityEngine.Rendering.ContextContainer") return true;
            }
            return false;
        }
        [MethodImpl(MethodImplOptions.NoInlining)]
        static ScriptableRenderPass NewGraphInput() { return new GraphInput(); }

        ScriptableRenderPass input;
        Camera owner;
        bool drawing, active;
        public bool Queued { get; private set; }
        public override void Create() { input = GraphPasses() ? NewGraphInput() : new Input(); }

        void Begin(ScriptableRenderContext context, Camera camera)
        {
            drawing = active && camera == owner && owner && owner.isActiveAndEnabled && !owner.targetTexture;
        }
        void End(ScriptableRenderContext context, Camera camera) { drawing = false; }

        public override void AddRenderPasses(ScriptableRenderer renderer, ref RenderingData data)
        {
            if (!drawing || !active || input == null || !ReferenceEquals(renderer, installed)) return;
            renderer.EnqueuePass(input);
            Queued = true;
        }

        static MotionRequest feature;
        static ScriptableRenderer installed;
        static List<ScriptableRendererFeature> list;
        const BindingFlags Members = BindingFlags.Instance | BindingFlags.NonPublic | BindingFlags.Public | BindingFlags.DeclaredOnly;

        static void Remove()
        {
            MotionRequest old = feature;
            if (ReferenceEquals(old, null)) return;
            old.drawing = old.active = false;
            // Remove by reference, even for a Unity object whose native side was already destroyed.
            if (list != null)
                for (int i = list.Count - 1; i >= 0; --i)
                    if (ReferenceEquals(list[i], old)) list.RemoveAt(i);
            RenderPipelineManager.beginCameraRendering -= old.Begin;
            RenderPipelineManager.endCameraRendering -= old.End;
            installed = null;
            list = null;
            feature = null;
            if (old) Object.Destroy(old);
        }

        // Skip 2D/custom renderers, stripped motion-vector shaders and unknown URP layouts.
        // Query named managed fields with checked types. Never assume offsets.
        static bool SupportsMotion(ScriptableRenderer renderer)
        {
            Type type = renderer.GetType();
            if (type != typeof(UniversalRenderer) ||
                !Enum.IsDefined(typeof(ScriptableRenderPassInput), ScriptableRenderPassInput.Motion)) return false;
            FieldInfo member = type.GetField("m_MotionVectorPass", Members);
            if (member == null || member.FieldType.FullName != "UnityEngine.Rendering.Universal.MotionVectorRenderPass")
                return false;
            object pass = member.GetValue(renderer);
            if (pass == null || pass.GetType() != member.FieldType) return false;
            FieldInfo material = member.FieldType.GetField("m_CameraMaterial", Members);
            FieldInfo objects = member.FieldType.GetField("m_ObjectMaterial", Members);
            return material != null && material.FieldType == typeof(Material) && (material.GetValue(pass) as Material)
                && (objects == null || (objects.FieldType == typeof(Material) && (objects.GetValue(pass) as Material)));
        }

        // A game need not tag its camera (How To Fish has no Camera.main): then the only camera that fills the window with a
        // base renderer. Two of them are no answer. In a method of its own, for a player whose build stripped allCameras.
        static Camera OnlyCamera()
        {
            Camera only = null;
            foreach (Camera camera in Camera.allCameras)
            {
                if (!NativeCanvases.FullScreen(camera)) continue;
                var data = camera.GetComponent(typeof(UniversalAdditionalCameraData)) as UniversalAdditionalCameraData;
                if (!data || data.renderType != CameraRenderType.Base) continue;
                if (only) return null;
                only = camera;
            }
            return only;
        }
        static Camera Owner()
        {
            Camera main = Camera.main;
            if (main) return main;
            try { return OnlyCamera(); }
            catch { return null; }
        }

        public static int Update(bool enable)
        {
            try
            {
                Camera camera = enable ? Owner() : null;
                UniversalAdditionalCameraData data = camera && camera.isActiveAndEnabled && !camera.targetTexture
                    ? camera.GetComponent(typeof(UniversalAdditionalCameraData)) as UniversalAdditionalCameraData : null;
                ScriptableRenderer renderer = data && data.renderType == CameraRenderType.Base ? data.scriptableRenderer : null;
                if (renderer != null && feature && feature.owner == camera && ReferenceEquals(installed, renderer)
                    && list != null && list.Contains(feature) && SupportsMotion(renderer)) return feature.Queued ? 3 : 1;
                Remove();
                if (renderer == null) return enable ? 4 : 0;
                if (!SupportsMotion(renderer)) return 8;
                PropertyInfo getter = typeof(ScriptableRenderer).GetProperty("rendererFeatures", Members);
                var features = getter == null ? null : getter.GetValue(renderer, null) as List<ScriptableRendererFeature>;
                if (features == null) return 8;
                feature = ScriptableObject.CreateInstance(typeof(MotionRequest)) as MotionRequest;
                if (!feature) return 8;
                if (feature.input == null) feature.Create();
                feature.owner = camera;
                installed = renderer;
                list = features;
                RenderPipelineManager.beginCameraRendering += feature.Begin;
                RenderPipelineManager.endCameraRendering += feature.End;
                list.Add(feature);
                feature.active = true;
                return 1;
            }
            catch
            {
                Remove();
                return 16;
            }
        }
    }

    static class NativeCanvases
    {
        // ScreenSpaceCamera follows renderScale even when Screen is native. Move only
        // top-level screen canvases for full-window game cameras to Unity's post-scene
        // overlay. Child canvases follow their root. Leave world and texture UI alone.
        sealed class Lease
        {
            public Canvas root;
            public Camera camera;
            public Camera after;
            public bool yielded;
        }
        static readonly List<Lease> leases = new List<Lease>();
        const int Limit = 128;

        internal static bool FullScreen(Camera camera)
        {
            if (!camera || !camera.isActiveAndEnabled || camera.targetTexture ||
                camera.cameraType != CameraType.Game || camera.targetDisplay != 0) return false;
            Rect r = camera.rect;
            return r.x == 0 && r.y == 0 && r.width == 1 && r.height == 1;
        }
        static bool Root(Canvas c)
        {
            return c && c.isActiveAndEnabled && c.isRootCanvas && c.targetDisplay == 0;
        }

        static void Restore(Lease item)
        {
            Canvas c = item.root;
            if (item.yielded || !c || c.renderMode != RenderMode.ScreenSpaceOverlay ||
                c.worldCamera != item.after) return;
            c.renderMode = RenderMode.ScreenSpaceCamera;
            if (item.camera && !c.worldCamera) c.worldCamera = item.camera;
        }

        public static int Update(bool scaled)
        {
            int owned = 0, existing = 0, skipped = 0;
            for (int i = leases.Count - 1; i >= 0; --i)
            {
                Lease item = leases[i];
                Canvas root = item.root;
                if (!scaled || !Root(root) || !FullScreen(item.camera))
                {
                    Restore(item);
                    leases.RemoveAt(i);
                }
                else if (item.yielded || root.renderMode != RenderMode.ScreenSpaceOverlay || root.worldCamera != item.after)
                    item.yielded = true; // don't re-apply a change the game undid
                else ++owned;
            }
            if (!scaled) return 0;
            Object[] canvases = Object.FindObjectsOfType(typeof(Canvas));
            foreach (Object obj in canvases)
            {
                Canvas c = obj as Canvas;
                if (!Root(c)) continue;
                bool tracked = false;
                foreach (Lease item in leases)
                    if (item.root == c) { tracked = true; break; }
                if (tracked) continue;
                if (c.renderMode == RenderMode.ScreenSpaceOverlay) { ++existing; continue; }
                if (c.renderMode != RenderMode.ScreenSpaceCamera || !FullScreen(c.worldCamera) || leases.Count >= Limit)
                { ++skipped; continue; }
                var lease = new Lease { root = c, camera = c.worldCamera, after = c.worldCamera };
                leases.Add(lease);
                c.renderMode = RenderMode.ScreenSpaceOverlay;
                lease.after = c.worldCamera;
                if (c.renderMode == RenderMode.ScreenSpaceOverlay) ++owned;
                else { lease.yielded = true; ++skipped; }
            }
            return (owned << 8) | (Math.Min(existing, 255) << 16) | (Math.Min(skipped, 127) << 24);
        }
    }

    // URP's own temporal anti-aliasing is a setting of each camera. DLSS takes its place on the finished picture, so while
    // DLSS runs the cameras drawn to the screen that have it go without, and with it goes the sub-pixel offset URP gives
    // them. Nothing else of theirs changes; a mode the game picks meanwhile is the game's.
    static class CameraTaa
    {
        sealed class Lease
        {
            public UniversalAdditionalCameraData data;
            public AntialiasingMode mode;
        }
        static readonly List<Lease> leases = new List<Lease>();
        const int Temporal = 3;    // AntialiasingMode.TemporalAntiAliasing: URP 14 and later, no other mode has the number
        const int Limit = 32;

        // How many cameras go without it.
        public static int Update(bool leaveOut)
        {
            for (int i = leases.Count - 1; i >= 0; --i)
            {
                Lease item = leases[i];
                if (item.data && leaveOut && item.data.antialiasing == AntialiasingMode.None) continue;
                if (item.data && !leaveOut && item.data.antialiasing == AntialiasingMode.None) item.data.antialiasing = item.mode;
                leases.RemoveAt(i);
            }
            if (!leaveOut) return 0;
            foreach (Camera camera in Camera.allCameras)
            {
                if (!camera || !camera.isActiveAndEnabled || camera.targetTexture || camera.cameraType != CameraType.Game
                    || camera.targetDisplay != 0 || leases.Count >= Limit) continue;
                var data = camera.GetComponent(typeof(UniversalAdditionalCameraData)) as UniversalAdditionalCameraData;
                if (!data || (int)data.antialiasing != Temporal) continue;
                leases.Add(new Lease { data = data, mode = data.antialiasing });
                data.antialiasing = AntialiasingMode.None;
            }
            return leases.Count;
        }
    }

    public static class UrpEvents
    {
        // Cameras whose temporal anti-aliasing is left out; -1: it failed (a stripped or unknown URP).
        public static int TemporalAa(int leaveOut)
        {
            try { return CameraTaa.Update(leaveOut != 0); }
            catch { return -1; }
        }

        public static int Reconcile(int vectors, int scaled)
        {
            int result;
            try { result = MotionRequest.Update(vectors != 0); }
            catch { result = 16; }
            try { result |= NativeCanvases.Update(scaled != 0); }
            catch { result |= 32; }
            return result;
        }
    }
}
