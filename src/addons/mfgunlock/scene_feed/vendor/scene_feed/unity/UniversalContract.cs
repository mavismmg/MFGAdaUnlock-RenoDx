// Only the compile and test reference for Unity.RenderPipelines.Universal.Runtime.
using System.Collections.Generic;
namespace UnityEngine.Rendering.Universal
{
    public struct RenderingData {}
    public enum CameraRenderType { Base, Overlay }
    public enum ScriptableRenderPassInput { Motion = 8 }
    public enum RenderPassEvent { BeforeRenderingPostProcessing = 550 }
    public class UniversalAdditionalCameraData : Behaviour
    {
        public CameraRenderType renderType { get; set; }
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
            foreach (var feature in rendererFeatures) feature.AddRenderPasses(this, ref data);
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
