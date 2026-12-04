package com.android.server.wm;
import android.app.ActivityOptions;
import android.app.IActivityTaskManager;
import android.content.pm.ActivityInfo;
import android.graphics.Rect;
import com.android.server.policy.WindowManagerPolicy;
import java.util.List;

class DisplayArea { public static class Tokens {} }
class RootDisplayArea {}
class DisplayContent { public boolean isTrusted() { return false; } }
class TaskDisplayArea {
    public TaskDisplayArea(DisplayContent dc, WindowManagerService wms, String name, int featureId) {}
    public int getDisplayId() { return 0; }
}
class DisplayAreaPolicy {
    public interface Provider {
        DisplayAreaPolicy instantiate(WindowManagerService wms, DisplayContent dc, RootDisplayArea root, DisplayArea.Tokens ime);
    }
}
class DisplayAreaPolicyBuilder {
    public static class Feature {
        public static class Builder {
            public Builder(WindowManagerPolicy p, String name, int id) {}
            public Builder and(int... types) { return this; }
            public Feature build() { return null; }
        }
    }
    public static class HierarchyBuilder {
        public HierarchyBuilder(RootDisplayArea root) {}
        public HierarchyBuilder setImeContainer(DisplayArea.Tokens ime) { return this; }
        public HierarchyBuilder setTaskDisplayAreas(List<TaskDisplayArea> list) { return this; }
        public HierarchyBuilder addFeature(Feature f) { return this; }
    }
    public static class Result extends DisplayAreaPolicy {}
    public DisplayAreaPolicyBuilder setRootHierarchy(HierarchyBuilder h) { return this; }
    public Result build(WindowManagerService wms) { return null; }
}
