// Only the compile and test reference for UnityEngine.UIModule.
namespace UnityEngine
{
    public enum RenderMode { ScreenSpaceOverlay, ScreenSpaceCamera, WorldSpace }
    public class Canvas : Behaviour
    {
        public Camera worldCamera { get; set; }
        public int targetDisplay { get; set; }
        public bool isRootCanvas { get; set; }
        public RenderMode renderMode { get; set; }
    }
}
