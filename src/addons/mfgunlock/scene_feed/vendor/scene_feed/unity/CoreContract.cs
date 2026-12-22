// Local build references and deterministic test doubles. Never deployed.
using System;
namespace UnityEngine
{
    public class Object
    {
        public bool destroyed;
        public static implicit operator bool(Object obj) { return obj != null; }
        public static bool operator ==(Object a, Object b)
        {
            bool an = ReferenceEquals(a, null), bn = ReferenceEquals(b, null);
            return ReferenceEquals(a, b) || (an && b.destroyed) || (bn && a.destroyed);
        }
        public static bool operator !=(Object a, Object b) { return !(a == b); }
        public override bool Equals(object obj) { return ReferenceEquals(this, obj); }
        public override int GetHashCode() { return base.GetHashCode(); }
        public static Object[] scene = new Object[0];
        public static Object[] FindObjectsOfType(Type type) { return scene; }
        public static void Destroy(Object obj) { obj.destroyed = true; }
    }
    public class ScriptableObject : Object
    {
        public static ScriptableObject CreateInstance(Type t) { return (ScriptableObject)Activator.CreateInstance(t); }
    }
    public class Material : Object {}
    public class RenderTexture : Object {}
    public class Component : Object
    {
        public Component data;
        public Component GetComponent(Type t) { return t.IsInstanceOfType(data) ? data : null; }
    }
    public class Behaviour : Component { public bool isActiveAndEnabled { get; set; } }
    public struct Rect
    {
        public float x { get; set; }
        public float y { get; set; }
        public float width { get; set; }
        public float height { get; set; }
    }
    public enum CameraType { Game = 1 }
    public class Camera : Behaviour
    {
        public static Camera main { get; set; }
        static Camera[] all = new Camera[0];
        public static Camera[] allCameras { get { return all; } set { all = value; } }
        public RenderTexture targetTexture { get; set; }
        public int targetDisplay { get; set; }
        public CameraType cameraType { get; set; }
        public Rect rect { get; set; }
    }
}
namespace UnityEngine.Rendering
{
    public struct ScriptableRenderContext {}
    public static class RenderPipelineManager
    {
        public static event Action<ScriptableRenderContext, Camera> beginCameraRendering;
        public static event Action<ScriptableRenderContext, Camera> endCameraRendering;
        public static void Dispatch(Camera c, Action render)
        {
            ScriptableRenderContext ctx = new ScriptableRenderContext();
            if (beginCameraRendering != null) beginCameraRendering(ctx, c);
            render();
            if (endCameraRendering != null) endCameraRendering(ctx, c);
        }
        public static bool Listening { get { return beginCameraRendering != null || endCameraRendering != null; } }
    }
}
