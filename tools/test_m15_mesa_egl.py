#!/usr/bin/env python3
"""Verify M15: libcxx (libc++.so.1), Mesa software EGL/GLES2/GBM (softpipe),
Wayland EGL swap, GTK4 GSK_RENDERER=gl, and Mutter 48 C foundation libraries
live on Weston 14.0.0 in SMP4 QEMU."""

from __future__ import annotations

import argparse
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile

from test_m5c_service import SESSION_PROMPT, pick_free_port, run_cmd
from test_m10a_nevfs_rw import DiskQemuSession
from test_m10c_pkg import build_spkg
from test_m11ab_ports import build_disk_image, start_http_server


CXX_PROBE_CPP = r"""
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct Base {
    virtual ~Base() = default;
    virtual int id() const = 0;
};

struct Derived : Base {
    int val = 48;
    int id() const override { return val; }
};

int main() {
    std::vector<std::string> items = {"mesa", "softpipe", "silt"};
    std::unordered_map<std::string, int> counts;
    for (size_t i = 0; i < items.size(); ++i) {
        counts[items[i]] = static_cast<int>(i + 1);
    }
    std::mutex mu;
    {
        std::lock_guard<std::mutex> lock(mu);
        if (counts["silt"] != 3) {
            std::cerr << "map mismatch\n";
            return 2;
        }
    }
    std::unique_ptr<Base> ptr = std::make_unique<Derived>();
    auto* d = dynamic_cast<Derived*>(ptr.get());
    if (!d || d->id() != 48) {
        std::cerr << "dynamic_cast failed\n";
        return 3;
    }
    std::cout << "M15_LIBCXX_RUNTIME: OK\n";
    return 0;
}
"""


GL_PROBE_C = r"""
#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include <lcms2.h>
#include <libdisplay-info/info.h>
#include <libdisplay-info/edid.h>
#include <libxcvt/libxcvt.h>
#include <xkbcommon/xkbcommon.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static GLuint compile_shader(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, NULL);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(sh, sizeof(log), NULL, log);
        fprintf(stderr, "shader compile failed: %s\n", log);
        return 0;
    }
    return sh;
}

static int test_headless_softpipe(void) {
    EGLDisplay dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (dpy == EGL_NO_DISPLAY) {
        dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    }
    if (dpy == EGL_NO_DISPLAY) {
        fprintf(stderr, "eglGetPlatformDisplay(SURFACELESS) failed: 0x%x\n", eglGetError());
        return -1;
    }
    EGLint maj = 0, min = 0;
    if (!eglInitialize(dpy, &maj, &min)) {
        fprintf(stderr, "eglInitialize failed: 0x%x\n", eglGetError());
        return -1;
    }
    if (!eglBindAPI(EGL_OPENGL_ES_API)) {
        fprintf(stderr, "eglBindAPI failed: 0x%x\n", eglGetError());
        return -1;
    }
    const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLConfig cfg = NULL;
    EGLint ncfg = 0;
    if (!eglChooseConfig(dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
        fprintf(stderr, "eglChooseConfig failed: 0x%x\n", eglGetError());
        return -1;
    }
    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    if (ctx == EGL_NO_CONTEXT) {
        fprintf(stderr, "eglCreateContext failed: 0x%x\n", eglGetError());
        return -1;
    }
    if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
        fprintf(stderr, "eglMakeCurrent(surfaceless) failed: 0x%x\n", eglGetError());
        return -1;
    }

    const char* vendor = (const char*)glGetString(GL_VENDOR);
    const char* renderer = (const char*)glGetString(GL_RENDERER);
    const char* version = (const char*)glGetString(GL_VERSION);
    printf("GL_VENDOR=%s GL_RENDERER=%s GL_VERSION=%s\n",
           vendor ? vendor : "NULL",
           renderer ? renderer : "NULL",
           version ? version : "NULL");
    if (!renderer || !strstr(renderer, "softpipe")) {
        fprintf(stderr, "expected softpipe renderer\n");
        return -1;
    }

    GLuint tex = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "FBO incomplete\n");
        return -1;
    }

    glViewport(0, 0, 64, 64);
    glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    const char* vs_src =
        "attribute vec2 a_pos;\n"
        "void main() { gl_Position = vec4(a_pos, 0.0, 1.0); }\n";
    const char* fs_src =
        "precision mediump float;\n"
        "void main() { gl_FragColor = vec4(1.0, 0.0, 0.0, 1.0); }\n";
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) return -1;

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, "a_pos");
    glLinkProgram(prog);
    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        fprintf(stderr, "program link failed\n");
        return -1;
    }
    glUseProgram(prog);

    const GLfloat verts[] = {
         0.0f,  0.8f,
        -0.8f, -0.8f,
         0.8f, -0.8f,
    };
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, verts);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glFinish();

    uint8_t center[4] = {0}, corner[4] = {0};
    glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, center);
    glReadPixels(2, 62, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, corner);
    if (center[0] < 240 || center[1] > 15 || center[2] > 15) {
        fprintf(stderr, "center pixel unexpected: %u,%u,%u,%u\n",
                center[0], center[1], center[2], center[3]);
        return -1;
    }
    if (corner[0] > 15 || corner[1] > 15 || corner[2] < 240) {
        fprintf(stderr, "corner pixel unexpected: %u,%u,%u,%u\n",
                corner[0], corner[1], corner[2], corner[3]);
        return -1;
    }

    glDeleteProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &tex);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroyContext(dpy, ctx);
    eglTerminate(dpy);
    printf("M15_EGL_GLES2_SOFTPIPE: OK\n");
    fflush(stdout);
    return 0;
}

static void on_global(void* data, struct wl_registry* reg, uint32_t id,
                      const char* iface, uint32_t ver) {
    (void)ver;
    struct wl_compositor** comp = (struct wl_compositor**)data;
    if (strcmp(iface, "wl_compositor") == 0) {
        *comp = (struct wl_compositor*)wl_registry_bind(reg, id, &wl_compositor_interface, 4);
    }
}

static const struct wl_registry_listener reg_listener = {
    .global = on_global,
    .global_remove = NULL,
};

static int test_wayland_egl_swap(void) {
    struct wl_display* wl_dpy = wl_display_connect(NULL);
    if (!wl_dpy) {
        fprintf(stderr, "wl_display_connect failed\n");
        return -1;
    }
    struct wl_compositor* comp = NULL;
    struct wl_registry* reg = wl_display_get_registry(wl_dpy);
    wl_registry_add_listener(reg, &reg_listener, &comp);
    wl_display_roundtrip(wl_dpy);
    if (!comp) {
        fprintf(stderr, "missing wl_compositor\n");
        return -1;
    }
    struct wl_surface* surf = wl_compositor_create_surface(comp);
    struct wl_egl_window* win = wl_egl_window_create(surf, 64, 64);
    if (!surf || !win) {
        fprintf(stderr, "wl_egl_window_create failed\n");
        return -1;
    }

    EGLDisplay egl_dpy = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, wl_dpy, NULL);
    if (egl_dpy == EGL_NO_DISPLAY) {
        fprintf(stderr, "eglGetPlatformDisplay(WAYLAND) failed: 0x%x\n", eglGetError());
        return -1;
    }
    if (!eglInitialize(egl_dpy, NULL, NULL)) {
        fprintf(stderr, "eglInitialize(WAYLAND) failed: 0x%x\n", eglGetError());
        return -1;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfg_attrs[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    EGLConfig cfg = NULL;
    EGLint ncfg = 0;
    if (!eglChooseConfig(egl_dpy, cfg_attrs, &cfg, 1, &ncfg) || ncfg < 1) {
        fprintf(stderr, "eglChooseConfig(WAYLAND) failed: 0x%x\n", eglGetError());
        return -1;
    }
    const EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext ctx = eglCreateContext(egl_dpy, cfg, EGL_NO_CONTEXT, ctx_attrs);
    EGLSurface egl_surf = eglCreateWindowSurface(egl_dpy, cfg, (EGLNativeWindowType)win, NULL);
    if (ctx == EGL_NO_CONTEXT || egl_surf == EGL_NO_SURFACE) {
        fprintf(stderr, "eglCreateWindowSurface failed: 0x%x\n", eglGetError());
        return -1;
    }
    if (!eglMakeCurrent(egl_dpy, egl_surf, egl_surf, ctx)) {
        fprintf(stderr, "eglMakeCurrent(WAYLAND) failed: 0x%x\n", eglGetError());
        return -1;
    }
    glClearColor(0.1f, 0.7f, 0.3f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    if (!eglSwapBuffers(egl_dpy, egl_surf)) {
        fprintf(stderr, "eglSwapBuffers failed: 0x%x\n", eglGetError());
        return -1;
    }
    wl_display_roundtrip(wl_dpy);

    eglMakeCurrent(egl_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(egl_dpy, egl_surf);
    eglDestroyContext(egl_dpy, ctx);
    eglTerminate(egl_dpy);
    wl_egl_window_destroy(win);
    wl_surface_destroy(surf);
    wl_registry_destroy(reg);
    wl_display_disconnect(wl_dpy);
    printf("M15_WAYLAND_EGL_SWAP: OK\n");
    fflush(stdout);
    return 0;
}

static int test_mutter_predeps(void) {
    /* 1. lcms2 sRGB -> XYZ */
    cmsHPROFILE srgb = cmsCreate_sRGBProfile();
    cmsHPROFILE xyz = cmsCreateXYZProfile();
    cmsHTRANSFORM xf = cmsCreateTransform(srgb, TYPE_RGB_8, xyz, TYPE_XYZ_DBL, INTENT_PERCEPTUAL, 0);
    if (!srgb || !xyz || !xf) {
        fprintf(stderr, "lcms2 transform init failed\n");
        return -1;
    }
    uint8_t white[3] = {255, 255, 255};
    double out_xyz[3] = {0};
    cmsDoTransform(xf, white, out_xyz, 1);
    cmsDeleteTransform(xf);
    cmsCloseProfile(srgb);
    cmsCloseProfile(xyz);
    if (out_xyz[1] < 0.9 || out_xyz[1] > 1.1) {
        fprintf(stderr, "lcms2 unexpected Y=%f\n", out_xyz[1]);
        return -1;
    }

    /* 2. libdisplay-info EDID parse */
    uint8_t edid[128] = {
        0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00,
        0x4c, 0x2d, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00,
        0x01, 0x20, 0x01, 0x04, 0xa5, 0x3c, 0x22, 0x78,
        0x3a, 0xee, 0x95, 0xa3, 0x54, 0x4c, 0x99, 0x26,
        0x0f, 0x50, 0x54, 0x00, 0x00, 0x00, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
        0x02, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40,
        0x58, 0x2c, 0x45, 0x00, 0x56, 0x50, 0x21, 0x00,
        0x00, 0x1e,
    };
    uint8_t sum = 0;
    for (int i = 0; i < 127; i++) sum += edid[i];
    edid[127] = (uint8_t)(256 - sum);
    struct di_info* di = di_info_parse_edid(edid, sizeof(edid));
    if (!di || !di_info_get_edid(di)) {
        fprintf(stderr, "di_info_parse_edid failed\n");
        return -1;
    }
    di_info_destroy(di);

    /* 3. libxcvt 1920x1080@60 */
    struct libxcvt_mode_info* mode = libxcvt_gen_mode_info(1920, 1080, 60.0f, false, false);
    if (!mode || mode->hdisplay != 1920 || mode->vdisplay != 1080) {
        fprintf(stderr, "libxcvt_gen_mode_info failed\n");
        return -1;
    }
    free(mode);

    /* 4. xkbcommon + xkeyboard-config */
    struct xkb_context* xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_rule_names names = {
        .rules = "evdev",
        .model = "pc105",
        .layout = "us",
        .variant = NULL,
        .options = NULL,
    };
    struct xkb_keymap* km = xkb_keymap_new_from_names(xkb, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!km || xkb_keymap_num_mods(km) == 0) {
        fprintf(stderr, "xkb_keymap_new_from_names failed (check /usr/share/X11/xkb)\n");
        return -1;
    }
    xkb_keymap_unref(km);
    xkb_context_unref(xkb);

    printf("M15_MUTTER_PREDEPS: OK\n");
    fflush(stdout);
    return 0;
}

int main(void) {
    if (test_headless_softpipe() != 0) return 1;
    if (test_wayland_egl_swap() != 0) return 2;
    if (test_mutter_predeps() != 0) return 3;
    return 0;
}
"""


GTK_GL_C = r"""
#include <gtk/gtk.h>
#include <gsk/gsk.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    GtkApplication* app;
    GtkWidget* win;
    int done;
    int rc;
} State;

static gboolean on_tick(gpointer user_data) {
    State* st = (State*)user_data;
    if (st->done) return G_SOURCE_REMOVE;
    if (!gtk_widget_get_mapped(st->win)) return G_SOURCE_CONTINUE;
    GskRenderer* r = gtk_native_get_renderer(GTK_NATIVE(st->win));
    if (!r) return G_SOURCE_CONTINUE;
    const char* name = G_OBJECT_TYPE_NAME(r);
    if (!name || !strstr(name, "GL")) {
        fprintf(stderr, "expected GL GskRenderer, got %s\n", name ? name : "NULL");
        st->rc = 4;
        st->done = 1;
        g_application_quit(G_APPLICATION(st->app));
        return G_SOURCE_REMOVE;
    }
    printf("M15_GTK4_GL_RENDERER: OK (%s)\n", name);
    fflush(stdout);
    st->rc = 0;
    st->done = 1;
    g_application_quit(G_APPLICATION(st->app));
    return G_SOURCE_REMOVE;
}

static void on_activate(GtkApplication* app, gpointer user_data) {
    State* st = (State*)user_data;
    st->win = gtk_application_window_new(app);
    gtk_window_set_default_size(GTK_WINDOW(st->win), 240, 140);
    GtkWidget* lbl = gtk_label_new("M15 Mesa Softpipe GL");
    gtk_window_set_child(GTK_WINDOW(st->win), lbl);
    gtk_window_present(GTK_WINDOW(st->win));
    g_timeout_add(150, on_tick, st);
}

int main(int argc, char** argv) {
    GtkApplication* app = gtk_application_new("org.silt.M15GtkGl", G_APPLICATION_NON_UNIQUE);
    State st = { .app = app, .win = NULL, .done = 0, .rc = 1 };
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), &st);
    int run_rc = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return (st.rc != 0) ? st.rc : run_rc;
}
"""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--silt-source", type=Path, default=Path("/home/cv2/CLionProjects/silt-os"))
    ap.add_argument("--silt-build", type=Path, default=Path("/home/cv2/CLionProjects/silt-os/build"))
    ap.add_argument("--neva-source", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel"))
    ap.add_argument("--kernel", type=Path, default=Path("/home/cv2/CLionProjects/neva-microkernel/build-silt-external/neva.elf"))
    ap.add_argument("--smp", type=int, default=4)
    ap.add_argument("--save-disk", type=Path, default=None)
    ap.add_argument("--reuse-disk", type=Path, default=None)
    args = ap.parse_args()

    sdk_cc = args.silt_build / "sdk" / "bin" / "silt-cc"
    sdk_cxx = args.silt_build / "sdk" / "bin" / "silt-c++"
    sdk_pc = args.silt_build / "sdk" / "bin" / "silt-pkg-config"
    ports_repo = args.silt_build / "ports-repo"
    key_path = args.silt_source / "tests" / "pkg" / "dev-signing-key.pem"
    mkpkg = args.silt_source / "tools" / "mkpkg.py"

    gl_pc_flags = shlex.split(
        subprocess.check_output(
            [
                str(sdk_pc),
                "--cflags",
                "--libs",
                "egl",
                "glesv2",
                "wayland-client",
                "wayland-egl",
                "lcms2",
                "libdisplay-info",
                "libxcvt",
                "xkbcommon",
            ],
            text=True,
        )
    )
    gtk_pc_flags = shlex.split(
        subprocess.check_output(
            [str(sdk_pc), "--cflags", "--libs", "gtk4", "gtk4-wayland"],
            text=True,
        )
    )

    with tempfile.TemporaryDirectory() as td:
        td_path = Path(td)
        repo_dir = td_path / "repo"
        repo_dir.mkdir(parents=True)
        for spkg in ports_repo.glob("*.spkg"):
            shutil.copy2(spkg, repo_dir / spkg.name)

        app_root = td_path / "app-root"
        (app_root / "bin").mkdir(parents=True)

        cxx_src = td_path / "m15_cxx_probe.cpp"
        cxx_src.write_text(CXX_PROBE_CPP, encoding="utf-8")
        subprocess.run(
            [str(sdk_cxx), "-std=c++17", "-O2", str(cxx_src), "-o", str(app_root / "bin" / "m15-cxx-probe")],
            check=True,
        )

        gl_src = td_path / "m15_gl_probe.c"
        gl_src.write_text(GL_PROBE_C, encoding="utf-8")
        subprocess.run(
            [str(sdk_cc), "-O2", str(gl_src), *gl_pc_flags, "-o", str(app_root / "bin" / "m15-gl-probe")],
            check=True,
        )

        gtk_src = td_path / "m15_gtk_gl.c"
        gtk_src.write_text(GTK_GL_C, encoding="utf-8")
        subprocess.run(
            [str(sdk_cc), "-O2", str(gtk_src), *gtk_pc_flags, "-o", str(app_root / "bin" / "m15-gtk-gl")],
            check=True,
        )

        build_spkg(
            args.silt_source,
            key_path,
            {
                "name": "m15-mesa-probes",
                "version": "1.0.0",
                "release": 1,
                "summary": "M15 libcxx, Mesa softpipe, and Mutter predeps probes",
                "license": "MIT",
                "requires": [
                    "libcxx",
                    "mesa",
                    "gtk4",
                    "lcms2",
                    "libdisplay-info",
                    "libxcvt",
                    "xkeyboard-config",
                ],
            },
            app_root,
            repo_dir / "m15-mesa-probes-1.0.0-1.spkg",
        )
        subprocess.run([sys.executable, str(mkpkg), "repo", "--dir", str(repo_dir), "--key", str(key_path)], check=True)

        httpd, http_port = start_http_server(repo_dir)
        try:
            disk_img = td_path / "silt-m15.img"
            if args.reuse_disk:
                shutil.copy2(args.reuse_disk, disk_img)
            else:
                build_disk_image(args.silt_source, args.neva_source, args.silt_build, disk_img, size_mib=256)
            q = DiskQemuSession(
                args.neva_source / "tools",
                args.kernel,
                disk_img,
                args.smp,
                pick_free_port(),
                td_path / "m15.log",
            )
            q.start()
            try:
                if not q.read_until(SESSION_PROMPT, timeout=150):
                    raise TimeoutError("boot did not reach shell prompt")

                if args.reuse_disk:
                    run_cmd(q, "/bin/pkg repo remove main || true", "M15_RMR", timeout=30)
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M15_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M15_UPD", timeout=180)
                    uout = run_cmd(q, "/bin/pkg upgrade -y", "M15_UPG", timeout=1800)
                    assert "committed" in uout or "Nothing to do" in uout or "up to date" in uout, uout
                else:
                    run_cmd(q, f"/bin/pkg repo add main http://10.0.2.2:{http_port}", "M15_REPO", timeout=45)
                    run_cmd(q, "/bin/pkg update", "M15_UPD", timeout=180)
                    out = run_cmd(q, "/bin/pkg install -y m15-mesa-probes", "M15_INST", timeout=3600)
                    assert "committed" in out, out
                if args.save_disk:
                    run_cmd(q, "/bin/sync", "M15_SYNC", timeout=30)
                    shutil.copy2(disk_img, args.save_disk)

                run_cmd(q, "mkdir -p /var/lib/shell/run && chmod 700 /var/lib/shell/run", "M15_DIR", timeout=30)
                run_cmd(q, "export HOME=/var/lib/shell XDG_RUNTIME_DIR=/var/lib/shell/run XDG_DATA_DIRS=/usr/share", "M15_ENV0", timeout=30)
                run_cmd(q, "export WAYLAND_DISPLAY=/var/lib/wayland/wayland-0 GDK_BACKEND=wayland", "M15_ENV1", timeout=30)
                run_cmd(q, "export GSK_RENDERER=opengl GTK_A11Y=none LIBGL_ALWAYS_SOFTWARE=1", "M15_ENV2", timeout=30)
                run_cmd(q, "sleep 3", "M15_WAIT", timeout=30)

                out1 = run_cmd(q, "/bin/m15-cxx-probe", "M15_CXX", timeout=120)
                assert "M15_LIBCXX_RUNTIME: OK" in out1, out1

                out2 = run_cmd(q, "/bin/m15-gl-probe", "M15_GL", timeout=300)
                for expected in (
                    "M15_EGL_GLES2_SOFTPIPE: OK",
                    "M15_WAYLAND_EGL_SWAP: OK",
                    "M15_MUTTER_PREDEPS: OK",
                ):
                    assert expected in out2, f"missing {expected} in:\n{out2}"

                out3 = run_cmd(q, "/bin/m15-gtk-gl", "M15_GTKGL", timeout=300)
                assert "M15_GTK4_GL_RENDERER: OK" in out3, out3

                for pkg_name, tag in (
                    ("libcxx", "M15_V1"),
                    ("mesa", "M15_V2"),
                    ("lcms2", "M15_V3"),
                    ("libdisplay-info", "M15_V4"),
                    ("libxcvt", "M15_V5"),
                    ("xkeyboard-config", "M15_V6"),
                ):
                    vout = run_cmd(q, f"/bin/pkg verify {pkg_name}", tag, timeout=1200)
                    assert "OK" in vout, vout

                print("[m15] Mesa Softpipe EGL/GLES2 + libcxx + GTK4 GL + Mutter Predeps PASSED")
            except Exception:
                log_p = td_path / "m15.log"
                if log_p.exists():
                    lines = log_p.read_text(encoding="utf-8", errors="replace").splitlines()
                    print("=== m15.log (last 80 lines) ===", file=sys.stderr)
                    print("\n".join(lines[-80:]), file=sys.stderr)
                raise
            finally:
                q.kill()
        finally:
            httpd.shutdown()

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
