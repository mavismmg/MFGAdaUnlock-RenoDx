// Only the compile and test reference for Unity.RenderPipelines.Universal.Runtime.
using System.Collections.Generic;
using UnityEngine.Rendering.RenderGraphModule;
namespace UnityEngine.Rendering.Universal
{
    public struct RenderingData {}
    public enum CameraRenderType { Base, Overlay }
    public enum AntialiasingMode { None, FastApproximateAntialiasing, SubpixelMorphologicalAntiAliasing, TemporalAntiAliasing }
    public enum ScriptableRenderPassInput { Motion = 8 }
    public enum RenderPassEvent { BeforeRenderingPostProcessing = 550 }
    public class UniversalAdditionalCameraData : Behaviour
    {
        public CameraRenderType renderType { get; set; }
        public AntialiasingMode antialiasing { get; set; }
        public ScriptableRenderer scriptableRenderer { get; set; }
    }
    public abstract class ScriptableRendererFeature : ScriptableObject
    {
        public abstract void Create();
        public abstract void AddRenderPasses(ScriptableRenderer renderer, ref RenderingData data);
    }
    public abstract class ScriptableRenderPass
    {
        public ScriptableRenderPassInput input;
        public RenderPassEvent renderPassEvent { get; set; }
        public void ConfigureInput(ScriptableRenderPassInput mask) { input = mask; }
        public abstract void Execute(ScriptableRenderContext context, ref RenderingData data);
        // Unity 6 only. Its own version writes a warning to the player's log, every frame.
        public int unrecorded;
        public virtual void RecordRenderGraph(RenderGraph graph, ContextContainer frame) { ++unrecorded; }
    }
    public abstract class ScriptableRenderer
    {
        protected List<ScriptableRendererFeature> rendererFeatures { get; private set; }
        public List<ScriptableRendererFeature> Features { get { return rendererFeatures; } }
        public List<ScriptableRenderPass> queue = new List<ScriptableRenderPass>();
        public void EnqueuePass(ScriptableRenderPass pass) { queue.Add(pass); }
        protected ScriptableRenderer() { rendererFeatures = new List<ScriptableRendererFeature>(); }
        public void Draw()
        {
            RenderingData data = new RenderingData();
            int first = queue.Count;
            foreach (var feature in rendererFeatures) feature.AddRenderPasses(this, ref data);
            for (int i = first; i < queue.Count; ++i) queue[i].RecordRenderGraph(null, null);
        }
    }
    public class MotionVectorRenderPass
    {
        public Material m_CameraMaterial = new Material();
        public Material m_ObjectMaterial = new Material();
    }
    public sealed class UniversalRenderer : ScriptableRenderer
    { public MotionVectorRenderPass m_MotionVectorPass = new MotionVectorRenderPass(); }
}
