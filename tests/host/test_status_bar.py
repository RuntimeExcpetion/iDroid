# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise guest/panel/StatusBar.m provider selection and exclusion-area hooks."""
from pathlib import Path
import os
import re
import subprocess
import tempfile
import unittest


HARNESS_PREFIX = r"""
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void *id;
typedef struct FakeClass *Class;
typedef const char *SEL;
typedef void (*IMP)(void);
typedef bool BOOL;
#define YES true
#define NO false
#define RTLD_DEFAULT ((void *)0)

struct FakeMethod {
  const char *name;
  const char *type;
  IMP imp;
};

typedef struct FakeMethod *Method;

struct FakeClass {
  const char *name;
  struct FakeClass *superclass;
  struct FakeClass *metaclass;
  struct FakeMethod methods[16];
  int nmethods;
};

struct FakeScreen {
  double width, height, scale;
};

static struct FakeClass *g_classes[32];
static int g_nclasses;
static bool g_has_island;
static struct FakeClass *g_orig_provider_result;
static double g_orig_island_font = 16.0;
static int g_hooked_sensors;
static int g_hooked_insets;
static int g_hooked_frame;
static int g_hooked_content;

static void register_class(struct FakeClass *cls) {
  g_classes[g_nclasses++] = cls;
}

static void set_method(struct FakeClass *cls, const char *name, const char *type, IMP imp) {
  for (int i = 0; i < cls->nmethods; ++i) {
    if (!strcmp(cls->methods[i].name, name)) {
      cls->methods[i].type = type;
      cls->methods[i].imp = imp;
      return;
    }
  }
  cls->methods[cls->nmethods++] = (struct FakeMethod){name, type, imp};
}

static SEL sel_registerName(const char *name) { return name; }

static Class objc_lookUpClass(const char *name) {
  for (int i = 0; i < g_nclasses; ++i)
    if (!strcmp(g_classes[i]->name, name)) return g_classes[i];
  return NULL;
}

static Class object_getClass(id obj) {
  struct FakeClass *cls = (struct FakeClass *)obj;
  return cls ? cls->metaclass : NULL;
}

static Class class_getSuperclass(Class cls) { return cls ? cls->superclass : NULL; }
static const char *class_getName(Class cls) { return cls ? cls->name : "nil"; }

static Method class_getInstanceMethod(Class cls, SEL name) {
  for (Class c = cls; c; c = c->superclass)
    for (int i = 0; i < c->nmethods; ++i)
      if (!strcmp(c->methods[i].name, name)) return &c->methods[i];
  return NULL;
}

static const char *method_getTypeEncoding(Method m) { return m ? m->type : NULL; }
static IMP method_getImplementation(Method m) { return m ? m->imp : NULL; }

static IMP method_setImplementation(Method m, IMP imp) {
  IMP prev = m->imp;
  m->imp = imp;
  return prev;
}

static bool class_addMethod(Class cls, SEL name, IMP imp, const char *type) {
  for (int i = 0; i < cls->nmethods; ++i)
    if (!strcmp(cls->methods[i].name, name)) return false;
  set_method(cls, name, type, imp);
  return true;
}

static IMP class_replaceMethod(Class cls, SEL name, IMP imp, const char *type) {
  for (int i = 0; i < cls->nmethods; ++i) {
    if (!strcmp(cls->methods[i].name, name)) {
      IMP prev = cls->methods[i].imp;
      cls->methods[i].imp = imp;
      cls->methods[i].type = type;
      return prev;
    }
  }
  set_method(cls, name, type, imp);
  return NULL;
}

static bool fake_mg_get_bool(id key) {
  return key && !strcmp((const char *)key, "DeviceSupportsDynamicIsland") && g_has_island;
}

static void *dlsym(void *handle, const char *symbol) {
  (void)handle;
  if (!strcmp(symbol, "MGGetBoolAnswer")) return (void *)(uintptr_t)fake_mg_get_bool;
  return NULL;
}
"""

HARNESS_DISPATCH = r"""
static struct Box msg_box(id obj, SEL sel) {
  struct FakeScreen *s = (struct FakeScreen *)obj;
  if (!strcmp(sel, "bounds")) return (struct Box){0, 0, s->width, s->height};
  return (struct Box){0, 0, 0, 0};
}

static double msg_double(id obj, SEL sel) {
  struct FakeScreen *s = (struct FakeScreen *)obj;
  if (!strcmp(sel, "scale") || !strcmp(sel, "_deviceMainScreenScale")) return s->scale;
  return 0;
}

static struct Extent msg_extent(id obj, SEL sel) {
  struct FakeScreen *s = (struct FakeScreen *)obj;
  if (!strcmp(sel, "_deviceNativeScreenSizeInPoints")) return (struct Extent){s->width, s->height};
  return (struct Extent){0, 0};
}

static id msg_id(id obj, SEL sel) {
  (void)obj;
  (void)sel;
  return NULL;
}

static BOOL msg_bool_id(id obj, SEL sel, id arg) {
  (void)obj;
  (void)sel;
  (void)arg;
  return NO;
}

static void msg_void_transform(id obj, SEL sel, struct Transform t) {
  (void)obj;
  (void)sel;
  (void)t;
}
"""

HARNESS_MAIN = r"""
static struct Box g_orig_area_rect;

static Class orig_provider_imp(id self, SEL cmd, id screen, id info) {
  (void)self;
  (void)cmd;
  (void)screen;
  (void)info;
  return g_orig_provider_result;
}

static struct Box orig_notch_imp(id self, SEL cmd) {
  (void)self;
  (void)cmd;
  return (struct Box){90, 0, 210, 30};
}

static double orig_edge_imp(id self, SEL cmd) {
  (void)self;
  (void)cmd;
  return 45.0;
}

static double orig_font_imp(id self, SEL cmd) {
  (void)self;
  (void)cmd;
  return g_orig_island_font;
}

static struct Box orig_area_imp(id self, SEL cmd) {
  (void)self;
  (void)cmd;
  return g_orig_area_rect;
}

static struct Extent orig_sensors_imp(id self, SEL cmd) {
  (void)self;
  (void)cmd;
  return (struct Extent){126, 36.67};
}

static struct Insets orig_insets_imp(id self, SEL cmd) {
  (void)self;
  (void)cmd;
  return (struct Insets){11.33, 0, 0, 0};
}

static struct Box orig_frame_imp(id self, SEL cmd, struct Box bounds) {
  (void)self;
  (void)cmd;
  return bounds;
}

static void orig_void_imp(id self, SEL cmd) {
  (void)self;
  (void)cmd;
}

static struct FakeClass cls_fixed_meta, cls_fixed;
static struct FakeClass cls_split1170_meta, cls_split1170;
static struct FakeClass cls_split_wide_meta, cls_split_wide;
static struct FakeClass cls_dynamic_meta, cls_dynamic;
static struct FakeClass cls_island_meta, cls_island;
static struct FakeClass cls_native_island_meta, cls_native_island;
static struct FakeClass cls_shape_meta, cls_shape;
static struct FakeClass cls_metrics_meta, cls_metrics;
static struct FakeClass cls_controller_meta, cls_controller;
static struct FakeClass cls_side_meta, cls_side;
static struct FakeClass cls_element_meta, cls_element;

static void reset_env(const char *camera_hole, bool register_dynamic_base) {
  if (camera_hole) setenv("IDROID_CAMERA_HOLE", camera_hole, 1);
  else unsetenv("IDROID_CAMERA_HOLE");

  originalProvider = NULL;
  originalNotch = NULL;
  originalLeading = NULL;
  originalTrailing = NULL;
  originalIslandFontSize = NULL;
  originalArea = NULL;
  originalSensors = NULL;
  originalInsets = NULL;
  originalFrame = NULL;
  originalContent = NULL;
  split = NULL;
  dynamicSplit = NULL;
  islandBar = NULL;
  besideIsland = false;
  across = 0;
  line = 0;
  holeWidth = 0;
  holeHeight = 0;
  areaScale = 0;
  contentScale = 0;
  g_nclasses = 0;

  memset(&cls_fixed_meta, 0, sizeof cls_fixed_meta);
  memset(&cls_fixed, 0, sizeof cls_fixed);
  memset(&cls_split1170_meta, 0, sizeof cls_split1170_meta);
  memset(&cls_split1170, 0, sizeof cls_split1170);
  memset(&cls_split_wide_meta, 0, sizeof cls_split_wide_meta);
  memset(&cls_split_wide, 0, sizeof cls_split_wide);
  memset(&cls_dynamic_meta, 0, sizeof cls_dynamic_meta);
  memset(&cls_dynamic, 0, sizeof cls_dynamic);
  memset(&cls_island_meta, 0, sizeof cls_island_meta);
  memset(&cls_island, 0, sizeof cls_island);
  memset(&cls_native_island_meta, 0, sizeof cls_native_island_meta);
  memset(&cls_native_island, 0, sizeof cls_native_island);
  memset(&cls_shape_meta, 0, sizeof cls_shape_meta);
  memset(&cls_shape, 0, sizeof cls_shape);
  memset(&cls_metrics_meta, 0, sizeof cls_metrics_meta);
  memset(&cls_metrics, 0, sizeof cls_metrics);
  memset(&cls_controller_meta, 0, sizeof cls_controller_meta);
  memset(&cls_controller, 0, sizeof cls_controller);
  memset(&cls_side_meta, 0, sizeof cls_side_meta);
  memset(&cls_side, 0, sizeof cls_side);
  memset(&cls_element_meta, 0, sizeof cls_element_meta);
  memset(&cls_element, 0, sizeof cls_element);

  cls_fixed_meta.name = "STUIStatusBarVisualProvider_FixedSplit";
  set_method(&cls_fixed_meta, "visualProviderSubclassForScreen:visualProviderInfo:",
             "#32@0:8@16@24", (IMP)orig_provider_imp);
  cls_fixed.name = "STUIStatusBarVisualProvider_FixedSplit";
  cls_fixed.metaclass = &cls_fixed_meta;
  set_method(&cls_fixed, "notchRect", "{CGRect={CGPoint=dd}{CGSize=dd}}16@0:8", (IMP)orig_notch_imp);
  set_method(&cls_fixed, "leadingCenteringEdgeInset", "d16@0:8", (IMP)orig_edge_imp);
  set_method(&cls_fixed, "trailingCenteringEdgeInset", "d16@0:8", (IMP)orig_edge_imp);
  register_class(&cls_fixed);

  cls_split1170_meta.name = "STUIStatusBarVisualProvider_Split1170";
  cls_split1170.name = "STUIStatusBarVisualProvider_Split1170";
  cls_split1170.superclass = &cls_fixed;
  cls_split1170.metaclass = &cls_split1170_meta;
  register_class(&cls_split1170);

  cls_split_wide_meta.name = "STUIStatusBarVisualProvider_Split1170_Wide";
  set_method(&cls_split_wide_meta, "baseFontSize", "d16@0:8", (IMP)orig_font_imp);
  cls_split_wide.name = "STUIStatusBarVisualProvider_Split1170_Wide";
  cls_split_wide.superclass = &cls_fixed;
  cls_split_wide.metaclass = &cls_split_wide_meta;
  register_class(&cls_split_wide);

  cls_dynamic_meta.name = "STUIStatusBarVisualProvider_DynamicSplit";
  set_method(&cls_dynamic_meta, "baseFontSize", "d16@0:8", (IMP)orig_font_imp);
  cls_dynamic.name = "STUIStatusBarVisualProvider_DynamicSplit";
  cls_dynamic.metaclass = &cls_dynamic_meta;
  if (register_dynamic_base) register_class(&cls_dynamic);

  cls_island_meta.name = "STUIStatusBarVisualProvider_DynamicSplitMediumSmallIsland";
  cls_island_meta.superclass = &cls_dynamic_meta;
  cls_island.name = "STUIStatusBarVisualProvider_DynamicSplitMediumSmallIsland";
  cls_island.superclass = &cls_dynamic;
  cls_island.metaclass = &cls_island_meta;
  register_class(&cls_island);

  cls_native_island_meta.name = "STUIStatusBarVisualProvider_DynamicSplitMedium";
  cls_native_island_meta.superclass = &cls_dynamic_meta;
  cls_native_island.name = "STUIStatusBarVisualProvider_DynamicSplitMedium";
  cls_native_island.superclass = &cls_dynamic;
  cls_native_island.metaclass = &cls_native_island_meta;
  register_class(&cls_native_island);

  cls_shape.name = "UISDisplaySingleRectShape";
  cls_shape.metaclass = &cls_shape_meta;
  set_method(&cls_shape, "rect", "{CGRect={CGPoint=dd}{CGSize=dd}}16@0:8", (IMP)orig_area_imp);
  register_class(&cls_shape);

  cls_metrics.name = "SBUISystemApertureLayoutMetrics";
  cls_metrics.metaclass = &cls_metrics_meta;
  set_method(&cls_metrics, "sensorRegionSize", "{CGSize=dd}16@0:8", (IMP)orig_sensors_imp);
  set_method(&cls_metrics, "minimumScreenEdgeInsets", "{NSDirectionalEdgeInsets=dddd}16@0:8", (IMP)orig_insets_imp);
  set_method(&cls_metrics, "_deviceNativeScreenSizeInPoints", "{CGSize=dd}16@0:8", (IMP)orig_sensors_imp);
  set_method(&cls_metrics, "_deviceMainScreenScale", "d16@0:8", (IMP)orig_edge_imp);
  register_class(&cls_metrics);

  cls_controller.name = "SBSystemApertureViewController";
  cls_controller.metaclass = &cls_controller_meta;
  set_method(&cls_controller, "_currentFirstElement", "@16@0:8", (IMP)orig_void_imp);
  set_method(&cls_controller, "_frameForSensorRegionInBounds:",
             "{CGRect={CGPoint=dd}{CGSize=dd}}48@0:8{CGRect={CGPoint=dd}{CGSize=dd}}16", (IMP)orig_frame_imp);
  register_class(&cls_controller);

  cls_side.name = "_SAUIProvidedViewContainerView";
  cls_side.metaclass = &cls_side_meta;
  set_method(&cls_side, "layoutSubviews", "v16@0:8", (IMP)orig_void_imp);
  set_method(&cls_side, "elementView", "@16@0:8", (IMP)orig_void_imp);
  register_class(&cls_side);

  cls_element.name = "SAUIElementView";
  cls_element.metaclass = &cls_element_meta;
  set_method(&cls_element, "customTransformView", "@16@0:8", (IMP)orig_void_imp);
  register_class(&cls_element);

  installStatusBar();
  g_hooked_sensors = originalSensors != NULL;
  g_hooked_insets = originalInsets != NULL;
  g_hooked_frame = originalFrame != NULL;
  g_hooked_content = originalContent != NULL;
}

static Class call_provider(struct FakeScreen *screen) {
  Method m = class_getInstanceMethod(object_getClass((id)&cls_fixed),
                                     "visualProviderSubclassForScreen:visualProviderInfo:");
  return ((Class (*)(id, SEL, id, id))method_getImplementation(m))(
      (id)&cls_fixed, "visualProviderSubclassForScreen:visualProviderInfo:", (id)screen, NULL);
}

static struct Box call_area(void) {
  Method m = class_getInstanceMethod(&cls_shape, "rect");
  return ((struct Box (*)(id, SEL))method_getImplementation(m))((id)&cls_shape, "rect");
}

static double call_font(Class cls) {
  Method m = class_getInstanceMethod(object_getClass((id)cls), "baseFontSize");
  return ((double (*)(id, SEL))method_getImplementation(m))((id)cls, "baseFontSize");
}

static void assert_near(double a, double b) {
  assert(fabs(a - b) < 1e-6);
}

int main(void) {
  struct FakeScreen s390 = {390, 844, 3};
  struct FakeScreen s360 = {360, 800, 3};
  struct FakeScreen s393 = {393, 852, 3};
  g_orig_area_rect = (struct Box){133.5, 11.33, 126.0, 36.67};

  // 1. #5300 pixel-perfect mode: 1170x2532 (390 pt), Dynamic Island ON, no IDROID_CAMERA_HOLE.
  // Stock FixedSplit returns Split1170 (notch) and UISDisplaySingleRectShape reports the iPhone 14
  // notch at y = 0 (114.33, 0, 161.33, 33.67). We must switch to DynamicSplitMediumSmallIsland,
  // substitute the stock Dynamic Island exclusion rect centred on 390 pt, and leave the
  // camera-hole aperture hooks untouched.
  reset_env(NULL, true);
  assert(!g_hooked_sensors && !g_hooked_insets && !g_hooked_frame && !g_hooked_content);
  g_has_island = true;
  g_orig_provider_result = &cls_split1170;
  g_orig_area_rect = (struct Box){114.33, 0.0, 161.33, 33.67};
  assert(call_provider(&s390) == &cls_island);
  struct Box r = call_area();
  assert_near(r.x, (390.0 - 126.0) / 2.0);
  assert_near(r.y, 13.16);
  assert_near(r.width, 126.0);
  assert_near(r.height, 36.67);
  assert_near(call_font(&cls_island), 16.0 * 390.0 / 402.0);
  // Superclass DynamicSplit baseFontSize must remain untouched.
  assert_near(call_font(&cls_dynamic), 16.0);

  // 2. Non-stock screen (1080x2400 -> 360 pt), Dynamic Island ON, no camera hole, with an
  // island-shaped UISDisplaySingleRectShape (r.y > 0): originalProvider returns Nil; must pick
  // DynamicSplitMediumSmallIsland and centre the island exclusion rect horizontally on 360 pt.
  reset_env(NULL, true);
  g_has_island = true;
  g_orig_provider_result = NULL;
  g_orig_area_rect = (struct Box){133.5, 11.33, 126.0, 36.67};
  assert(call_provider(&s360) == &cls_island);
  r = call_area();
  assert_near(r.x, (360.0 - 126.0) / 2.0);
  assert_near(r.y, 11.33);
  assert_near(r.width, 126.0);
  assert_near(r.height, 36.67);
  assert_near(call_font(&cls_island), 16.0 * 360.0 / 402.0);

  // 3. Native Dynamic Island screen (393x852), Dynamic Island ON, no camera hole:
  // originalProvider already returns a DynamicSplit subclass -> preserve it and stock area/font.
  reset_env(NULL, true);
  g_has_island = true;
  g_orig_provider_result = &cls_native_island;
  assert(call_provider(&s393) == &cls_native_island);
  r = call_area();
  assert_near(r.x, 133.5);
  assert_near(r.y, 11.33);
  assert_near(call_font(&cls_island), 16.0);

  // 4. Fallback name check when STUIStatusBarVisualProvider_DynamicSplit base class is absent.
  reset_env(NULL, false);
  g_has_island = true;
  g_orig_provider_result = &cls_native_island;
  assert(call_provider(&s393) == &cls_native_island);
  g_orig_provider_result = &cls_split1170;
  assert(call_provider(&s390) == &cls_island);

  // 5. Dynamic Island OFF, no camera hole: stock Split1170 preserved; Nil falls back to Split1170_Wide.
  reset_env(NULL, true);
  g_has_island = false;
  g_orig_provider_result = &cls_split1170;
  assert(call_provider(&s390) == &cls_split1170);
  r = call_area();
  assert_near(r.x, 133.5);
  g_orig_provider_result = NULL;
  assert(call_provider(&s360) == &cls_split_wide);

  // 6. Camera hole present (full-screen mode) with Dynamic Island ON:
  // installs aperture hooks and positions the exclusion area on the camera hole.
  reset_env("23.16,21.63,21.63", true);
  assert(g_hooked_sensors && g_hooked_insets && g_hooked_frame && g_hooked_content);
  g_has_island = true;
  g_orig_provider_result = &cls_split1170;
  assert(call_provider(&s390) == &cls_island);
  r = call_area();
  struct Extent expected = island(390.0, 3.0);
  assert_near(r.x, (390.0 - expected.width) / 2.0);
  assert_near(r.y, 23.16 + 3.4 - expected.height / 2.0);
  assert_near(r.width, expected.width);
  assert_near(r.height, expected.height);

  // 7. Camera hole present with Dynamic Island OFF: uses Split1170_Wide.
  reset_env("23.16,21.63,21.63", true);
  g_has_island = false;
  g_orig_provider_result = &cls_split1170;
  assert(call_provider(&s390) == &cls_split_wide);

  puts("StatusBarTest OK");
  return 0;
}
"""


class StatusBarTest(unittest.TestCase):
    def test_provider_and_exclusion_area(self):
        source = (Path(__file__).resolve().parents[2] / "guest/panel/StatusBar.m").read_text()
        body = re.sub(r"^#(?:import|include)\s+<[^>]+>\n", "", source, flags=re.MULTILINE)
        body = body.replace("__attribute__((constructor)) ", "")
        body = re.sub(r'@("[^"]*")', r"((id)\1)", body)
        replacements = [
            ("((struct Box (*)(id, SEL))objc_msgSend)", "msg_box"),
            ("((double (*)(id, SEL))objc_msgSend)", "msg_double"),
            ("((struct Extent (*)(id, SEL))objc_msgSend)", "msg_extent"),
            ("((id (*)(id, SEL))objc_msgSend)", "msg_id"),
            ("((BOOL (*)(id, SEL, id))objc_msgSend)", "msg_bool_id"),
            ("((void (*)(id, SEL, struct Transform))objc_msgSend)", "msg_void_transform"),
        ]
        for old, new in replacements:
            self.assertIn(old, body)
            body = body.replace(old, new)
        self.assertNotIn("objc_msgSend", body)

        # Insert typed dispatch helpers after struct Transform is declared.
        marker = "struct Transform { double m[16]; };"
        self.assertIn(marker, body)
        idx = body.index(marker) + len(marker)
        # Move struct Box / Extent / Transform declarations ahead of dispatch helpers by injecting
        # prototypes for msg_* before the source body and their definitions right after Transform.
        prototypes = (
            "struct Box; struct Extent; struct Transform;\n"
            "static struct Box msg_box(id, SEL);\n"
            "static double msg_double(id, SEL);\n"
            "static struct Extent msg_extent(id, SEL);\n"
            "static id msg_id(id, SEL);\n"
            "static BOOL msg_bool_id(id, SEL, id);\n"
            "static void msg_void_transform(id, SEL, struct Transform);\n"
        )
        program = (
            HARNESS_PREFIX
            + prototypes
            + body[:idx]
            + "\n"
            + HARNESS_DISPATCH
            + body[idx:]
            + "\n"
            + HARNESS_MAIN
        )
        with tempfile.TemporaryDirectory() as folder:
            src = Path(folder) / "status_bar_test.c"
            exe = Path(folder) / "status_bar_test"
            src.write_text(program)
            subprocess.run(
                [os.environ.get("CC", "cc"), "-std=c11", "-O1", "-Wall", "-Wextra",
                 "-Wno-unused-parameter", "-Werror", str(src), "-lm", "-o", str(exe)],
                check=True,
                timeout=30,
            )
            out = subprocess.check_output([str(exe)], text=True, timeout=10)
            self.assertIn("StatusBarTest OK", out)


if __name__ == "__main__":
    unittest.main()
