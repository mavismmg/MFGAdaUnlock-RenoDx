using System;
using UnityEngine;
using UnityEngine.Rendering;
using UnityEngine.Rendering.Universal;
using SceneFeed;
using Object = UnityEngine.Object;

static class UrpTests
{
    static void Check(bool ok, string why) { if (!ok) throw new InvalidOperationException(why); }

    static Camera GameCamera(ScriptableRenderer renderer)
    {
        return new Camera {
            isActiveAndEnabled = true, cameraType = CameraType.Game, rect = new Rect { width = 1, height = 1 },
            data = new UniversalAdditionalCameraData { scriptableRenderer = renderer }
        };
    }

    static Canvas Ui(Camera camera)
    {
        return new Canvas { isRootCanvas = true, isActiveAndEnabled = true,
            renderMode = RenderMode.ScreenSpaceCamera, worldCamera = camera };
    }

    static void Main()
    {
        var expected = new System.Collections.Generic.List<string>(new string[] {
            "mscorlib", "UnityEngine.CoreModule", "UnityEngine.UIModule", "Unity.RenderPipelines.Universal.Runtime"
        });
        foreach (var reference in typeof(UrpEvents).Assembly.GetReferencedAssemblies())
            Check(expected.Remove(reference.Name), "unexpected managed dependency " + reference.Name);
        Check(expected.Count == 0, "missing managed dependency");
        var renderer = new UniversalRenderer();
        var other = new UniversalRenderer();
        var main = Camera.main = GameCamera(renderer);
        var another = GameCamera(other);
        var target = GameCamera(renderer);
        target.targetTexture = new RenderTexture();
        var split = GameCamera(renderer);
        split.rect = new Rect { width = 0.5f, height = 1 };
        var screen = Ui(main);
        var overlay = Ui(main);
        overlay.renderMode = RenderMode.ScreenSpaceOverlay;
        var world = Ui(main);
        world.renderMode = RenderMode.WorldSpace;
        var nested = Ui(main);
        nested.isRootCanvas = false;
        var texture = Ui(target);
        var partial = Ui(split);
        var second = Ui(main);
        second.targetDisplay = 1;
        Object.scene = new Object[] { screen, overlay, world, nested, texture, partial, second };
        Check(UrpEvents.Reconcile(0, 0) == 0, "off");
        int code = UrpEvents.Reconcile(1, 1);
        Check((code & 0xffffff) == 0x010101 && renderer.Features.Count == 1, "one feature and one native canvas");
        Check(screen.renderMode == RenderMode.ScreenSpaceOverlay && overlay.renderMode == RenderMode.ScreenSpaceOverlay
            && world.renderMode == RenderMode.WorldSpace, "native overlay and world");
        foreach (var untouched in new Canvas[] { nested, texture, partial, second })
            Check(untouched.renderMode == RenderMode.ScreenSpaceCamera, "excluded canvas");
        renderer.Draw();
        RenderPipelineManager.Dispatch(another, renderer.Draw);
        RenderPipelineManager.Dispatch(main, other.Draw);
        Check(renderer.queue.Count == 0 && other.queue.Count == 0, "no other camera or renderer");
        RenderPipelineManager.Dispatch(main, renderer.Draw);
        Check(renderer.queue.Count == 1 && renderer.queue[0].input == ScriptableRenderPassInput.Motion,
            "URP pass requested motion");
        Check((UrpEvents.Reconcile(1, 1) & 255) == 3 && renderer.Features.Count == 1, "no duplicate on refresh");
        Camera.main = another;
        Check(UrpEvents.Reconcile(1, 0) == 1 && renderer.Features.Count == 0 && other.Features.Count == 1,
            "follow main camera");
        Check(screen.renderMode == RenderMode.ScreenSpaceCamera && screen.worldCamera == main
            && overlay.renderMode == RenderMode.ScreenSpaceOverlay, "restore owned canvas only");
        RenderPipelineManager.Dispatch(another, other.Draw);
        Check(other.queue.Count == 1, "new renderer receives requests");
        Check((UrpEvents.Reconcile(0, 1) & 255) == 0 && !RenderPipelineManager.Listening && other.Features.Count == 0,
            "camera vectors disabled independently");
        screen.renderMode = RenderMode.WorldSpace;
        UrpEvents.Reconcile(0, 1);
        UrpEvents.Reconcile(0, 0);
        Check(screen.renderMode == RenderMode.WorldSpace, "game owns changed mode");
        screen.renderMode = RenderMode.ScreenSpaceCamera;
        UrpEvents.Reconcile(0, 1);
        screen.worldCamera = another;
        UrpEvents.Reconcile(0, 0);
        Check(screen.worldCamera == another && screen.renderMode == RenderMode.ScreenSpaceOverlay, "changed owner");
        other.m_MotionVectorPass.m_CameraMaterial = null;
        Check(UrpEvents.Reconcile(1, 0) == 8 && other.Features.Count == 0, "missing shader");
        other.m_MotionVectorPass.m_CameraMaterial = new Material();
        other.m_MotionVectorPass.m_ObjectMaterial = null;
        Check(UrpEvents.Reconcile(1, 0) == 8 && other.Features.Count == 0, "missing object shader");
        Camera.main = target;
        Check(UrpEvents.Reconcile(1, 0) == 4 && renderer.Features.Count == 0, "offscreen camera");
        Camera.main = main;
        Check(UrpEvents.Reconcile(1, 0) == 1, "recreated");
        Object.Destroy(main);
        Check(UrpEvents.Reconcile(1, 0) == 4 && renderer.Features.Count == 0 && !RenderPipelineManager.Listening,
            "destroyed camera cleanup");
        Check(UrpEvents.Reconcile(0, 0) == 0, "clean exit");
        Console.WriteLine("URP motion input, camera lifetime, canvas exclusions, ownership and restore passed");
    }
}
