#define _GNU_SOURCE
#include "fonts.h"
#include "fractional-scale-v1-client-protocol.h"
#include "solar.h"
#include "starlink.h"
#include "viewporter-client-protocol.h"
#include "wlr-layer-shell-client-protocol.h"
#include "xdg-shell-client-protocol.h"
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <math.h>
#include <png.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#define PI 3.14159265358979323846
#define MAX_CITIES 512
#define MAX_VERTICES 80000
#define MAX_STARS 10000
static struct wl_display *display;
static struct wp_viewporter *viewporter;
static struct wp_viewport *viewport;
static struct wp_fractional_scale_manager_v1 *frac_scale_mgr;
static struct wp_fractional_scale_v1 *frac_scale;
static int wake_pipe[2] = {-1, -1};
static struct wl_compositor *compositor;
static struct wl_surface *surface;
static struct wl_output *output;
static struct zwlr_layer_shell_v1 *layer_shell;
static struct zwlr_layer_surface_v1 *layer;
static struct xdg_wm_base *wm;
static struct xdg_surface *xdg_surface;
static struct xdg_toplevel *toplevel;
static struct wl_egl_window *egl_window;
static struct wl_callback *frame_callback;
static EGLDisplay ed;
static EGLSurface es;
static EGLContext ec;
static volatile sig_atomic_t running = 1, paused = 0;
static int width = 1200, height = 750, configured = 0, frame_ready = 1, preview = 0,
           frame_count = 0, static_mode = 0, scale_override = 0;
static double fps = 30, render_scale = 1.0, period = 450, duration = 0, start, now, epoch = 0,
              sim_time = 0, prev_frame_mono = -1;
static int was_paused = 0;
static const char *capture = NULL, *output_name = NULL;
static char assets[4096] = "assets";
static GLuint earth_program, atmo_program, sat_program, sprite_program, earth_vbo, earth_ibo,
    atmo_vbo, sat_vbo, sprite_vbo, textures[4];
static struct {
    GLint screen, center, radius, cam, tilt, sun, sun_view, sun_half, phase_rm, daymap, nightmap,
        atmo_lut;
} u_earth;
static struct {
    GLint screen, center, radius, sun_view, phase_rm, atmo_lut;
} u_atmo;
static struct {
    GLint screen, center, radius, sim_now, px_scale, pass_front, rot, sun, sun_view;
} u_sat;
static struct {
    GLint screen, atlas;
} u_sprite;
static GTimeZone *local_tz;
static time_t clock_cache_sec = -1;
static char local_clock_str[16];
static int atlas_w = 1024, atlas_h = 256;
static int earth_indices, atmo_vertices;
static float cam, tilt = 15 * PI / 180, cx, cy, radius;
static int indices[MAX_CITIES], history_count = 0;
static double history_born[MAX_CITIES];
/* Continuous drift is applied equally to every displayed and target position.
   New arrivals shift every older target by the same amount, and a common
   capped velocity closes the gap without row-specific easing rhythms. */
static float list_y[MAX_CITIES], list_target[MAX_CITIES];
static double list_prev_now = -1;
static int list_prev_h = 0;
#define MAX_SAT_HISTORY 32
static StarlinkSat starlinks[MAX_STARLINK];
static int starlink_count = 0, sat_scan_cursor = 0;
static int sat_history[MAX_SAT_HISTORY], sat_history_count = 0;
static double sat_history_born[MAX_SAT_HISTORY], sat_last_trigger = -100.0;
static float sat_list_y[MAX_SAT_HISTORY], sat_list_target[MAX_SAT_HISTORY];
typedef struct {
    float sx, sy, x1, y2, z2, lit;
    float lat_deg, lon_deg, ground_ndl;
    int sunlit;
} SatView;
static SatView sat_hist_views[MAX_SAT_HISTORY];
typedef struct {
    char *name, *country;
    double population, lat, lon, born, previous_position;
    GTimeZone *tz;
    char clock_str[16];
} City;
static City cities[MAX_CITIES];
static int city_count;
typedef struct {
    float x, y, z, magnitude, r, g, b, alpha;
} Star;
static Star stars[MAX_STARS];
static int star_count;
typedef struct {
    float x, y, u, v, r, g, b, a, sharpening;
} Sprite;
static Sprite sprites[MAX_VERTICES];
static int sprite_count;
static double monotime(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec * 1e-9;
}
static void die(const char *s) {
    fprintf(stderr, "cities-earth: %s\n", s);
    exit(1);
}
static float clampf(float x, float a, float b) {
    return fminf(b, fmaxf(a, x));
}
static void signal_handler(int s) {
    if (s == SIGUSR1)
        paused = 1;
    else if (s == SIGUSR2)
        paused = 0;
    else
        running = 0;
    int saved = errno;
    if (wake_pipe[1] >= 0) {
        char c = 1;
        ssize_t ignored = write(wake_pipe[1], &c, 1);
        (void)ignored;
    }
    errno = saved;
}
static GLuint shader(GLenum type, const char *source) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &source, NULL);
    glCompileShader(s);
    GLint ok;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        glGetShaderInfoLog(s, sizeof log, NULL, log);
        die(log);
    }
    return s;
}
static GLuint program(const char *vs, const char *fs) {
    GLuint p = glCreateProgram(), v = shader(GL_VERTEX_SHADER, vs),
           f = shader(GL_FRAGMENT_SHADER, fs);
    glAttachShader(p, v);
    glAttachShader(p, f);
    glBindAttribLocation(p, 0, "position");
    glBindAttribLocation(p, 1, "uv");
    glBindAttribLocation(p, 2, "color");
    glBindAttribLocation(p, 3, "sharpening");
    glLinkProgram(p);
    GLint ok;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok)
        die("shader link failed");
    glDeleteShader(v);
    glDeleteShader(f);
    return p;
}
static GLuint texture(const char *name) {
    char path[8192];
    snprintf(path, sizeof path, "%s/%s", assets, name);
    png_image im = {.version = PNG_IMAGE_VERSION};
    if (!png_image_begin_read_from_file(&im, path))
        die(path);
    im.format = PNG_FORMAT_RGBA;
    void *pixels = malloc(PNG_IMAGE_SIZE(im));
    if (!pixels || !png_image_finish_read(&im, NULL, pixels, 0, NULL))
        die("PNG decode failed");
    if (!strcmp(name, "atlas.png")) {
        atlas_w = im.width;
        atlas_h = im.height;
    }
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, im.width, im.height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 pixels);
    /* The 8K Earth maps contain detail far below one screen pixel, especially
       isolated night lights. Trilinear mip filtering keeps that detail from
       flickering as the globe rotates. It also preserves the atlas's smooth
       minification for bitmap glyphs and point sprites. */
    glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S,
                    strcmp(name, "atlas.png") == 0 ? GL_CLAMP_TO_EDGE : GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    free(pixels);
    png_image_free(&im);
    return tex;
}
/* Precompute the 2D solar-transmittance LUT (mu x h) once on CPU using the exact
   Rayleigh + Mie + Ozone Chapman optical depth + Earth penumbra, stored in sqrt
   space for smooth twilight precision. Replaces 18-36 per-pixel Chapman calls with
   a single cached L1 texture fetch. */
static double atmo_chapman_up(double X, double mu) {
    return 2.0 / (mu + sqrt(mu * mu + (2.5464791 / X) * (1.0 - mu * mu)));
}
static double atmo_od_sun_h(double r, double mu, double H) {
    double h = fmax(r - 1.0, 0.0), X = r / H;
    if (mu >= 0.0)
        return H * exp(-h / H) * atmo_chapman_up(X, mu);
    double rt = r * sqrt(fmax(1.0 - mu * mu, 0.0));
    double ht = fmax(rt - 1.0, 0.0);
    double hz = sqrt(1.5707963 * rt / H) * exp(-ht / H);
    double up = atmo_chapman_up(X, -mu) * exp(-h / H);
    return H * fmax(2.0 * hz - up, 0.0);
}
static double smoothstep_d(double e0, double e1, double x) {
    double t = fmin(1.0, fmax(0.0, (x - e0) / (e1 - e0)));
    return t * t * (3.0 - 2.0 * t);
}
static GLuint build_atmo_lut(void) {
    enum { W = 256, H = 64 };
    unsigned char pixels[W * H * 4];
    const double bR[3] = {2.2, 6.3, 19.6};
    const double bO[3] = {1.5, 4.4, 0.18};
    const double bM = 3.2 * 1.12;
    for (int y = 0; y < H; y++) {
        double v = (double)y / (H - 1);
        double h = (v * v) * 0.052;
        double r = 1.0 + h;
        for (int x = 0; x < W; x++) {
            double u = (double)x / (W - 1);
            double mu = -0.36 + (u * u) * 1.36;
            double sh = 1.0;
            if (mu < 0.0) {
                double rt = r * sqrt(fmax(1.0 - mu * mu, 0.0));
                sh = smoothstep_d(0.9965, 1.0025, rt);
            }
            unsigned char *dst = pixels + (y * W + x) * 4;
            if (sh <= 0.001) {
                dst[0] = dst[1] = dst[2] = 0;
                dst[3] = 255;
            } else {
                double odR = atmo_od_sun_h(r, mu, 0.0078);
                double odM = atmo_od_sun_h(r, mu, 0.0018);
                double odO = 0.60 * atmo_od_sun_h(r, mu, 0.0135);
                for (int c = 0; c < 3; c++) {
                    double t = sh * exp(-(bR[c] * odR + bM * odM + bO[c] * odO));
                    double s = sqrt(fmin(1.0, fmax(0.0, t)));
                    dst[c] = (unsigned char)lround(s * 255.0);
                }
                dst[3] = 255;
            }
        }
    }
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return tex;
}
/* Shared physically-based Rayleigh + Mie + Ozone single-scattering atmosphere
   (LUT-accelerated Chapman solar optical depth + Earth penumbra + ACES filmic tonemap).
   Shared verbatim between earth_program and atmo_program so the surface-to-limb
   horizon transition is mathematically continuous with zero seam or double-glow. */
#define ATMO_GLSL_COMMON                                                                       \
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\nprecision highp float;\n#else\nprecision mediump "     \
    "float;\n#endif\n"                                                                         \
    "uniform sampler2D atmo_lut;"                                                              \
    "const float ATMO_R=1.052;"                                                                \
    "const float H_R=0.0078;const float H_M=0.0018;"                                           \
    "const vec3 BETA_R=vec3(2.2,6.3,19.6);"                                                    \
    "const float BETA_M=3.2;"                                                                  \
    "const vec3 BETA_O=vec3(1.5,4.4,0.18);"                                                    \
    "vec3 sun_trans(float rp,float mu){"                                                       \
    "if(mu<=-0.36)return vec3(0.0);"                                                           \
    "vec2 uv=sqrt(clamp(vec2((mu+0.36)*0.73529412,(rp-1.0)*19.230769),0.0,1.0));"              \
    "vec3 s=texture2D(atmo_lut,uv*vec2(255.0/256.0,63.0/64.0)+vec2(0.5/256.0,0.5/64.0)).rgb;"  \
    "return s*s;}"                                                                             \
    "float aces_s(float x){return (x*(2.51*x+0.03))/(x*(2.43*x+0.59)+0.14);}"                  \
    "vec3 tonemap(vec3 c){"                                                                    \
    "c=max(c,vec3(0.0))*0.66;"                                                                 \
    "float lum=dot(c,vec3(0.2126,0.7152,0.722*0.1));"                                          \
    "vec3 lumMapped=c*(aces_s(lum)/max(lum,1e-5));"                                            \
    "vec3 chMapped=(c*(2.51*c+0.03))/(c*(2.43*c+0.59)+0.14);"                                  \
    "vec3 m=mix(lumMapped,chMapped,0.35);"                                                     \
    "return pow(clamp(m,0.0,1.0),vec3(1.0/2.2));}"

static void setup_gl(void) {
    earth_program = program(
        "attribute vec3 position;attribute vec2 uv;uniform vec2 screen,center;uniform float "
        "radius,cam,tilt;uniform vec3 sun;varying vec2 texcoord;varying vec3 vN;varying float "
        "daylight;void main(){float x=position.x*cos(cam)-position.z*sin(cam);float "
        "z=position.x*sin(cam)+position.z*cos(cam);float "
        "y=position.y*cos(tilt)-z*sin(tilt);z=position.y*sin(tilt)+z*cos(tilt);vec2 "
        "p=center+radius*vec2(x,-y);gl_Position=vec4(p.x/screen.x*2.0-1.0,1.0-p.y/"
        "screen.y*2.0,-z*.5,1.0);texcoord=uv;vN=vec3(x,y,z);daylight=dot(position,sun);}",
        ATMO_GLSL_COMMON
        "uniform sampler2D daymap,nightmap;uniform vec3 sun_view,sun_half;"
        "uniform vec2 phase_rm;uniform float radius;"
        "varying vec2 texcoord;varying vec3 vN;varying float daylight;void main(){"
        "if(vN.z<0.0)discard;"
        "vec2 p=vN.xy;float r2=dot(p,p);float r=sqrt(r2);"
        "float aa=1.6/max(radius,1.0);"
        "float edgeA=smoothstep(0.9994,0.9994-aa,r);"
        "if(edgeA<=0.001)discard;"
        "float zSurf=sqrt(max(1.0-r2,0.0));"
        "vec3 N=vec3(p,zSurf);vec3 L=sun_view;"
        "float ndl=dot(N,L);"
        "vec3 Lground=vec3(0.0);"
        /* Skip 8K daymap fetch + specular math on pure night hemisphere (ndl <= -0.11). */
        "if(ndl>-0.11){"
        "vec3 dSrgb=texture2D(daymap,texcoord).rgb;"
        "vec3 albedo=pow(max(dSrgb,vec3(0.0)),vec3(2.2));"
        "vec3 tSunG=sun_trans(1.0002,ndl);"
        "float diff=max(ndl,0.0);"
        "float twi=smoothstep(-0.10,0.20,ndl);"
        "vec3 skyFill=vec3(0.006,0.014,0.032)*twi*mix(0.45,1.0,clamp(zSurf,0.0,1.0));"
        "float ocean=smoothstep(0.035,0.16,dSrgb.b-max(dSrgb.r,dSrgb.g*0.94))*"
        "smoothstep(0.46,0.12,dSrgb.r);"
        "float ndh=max(dot(N,sun_half),0.0);"
        "float spec=(pow(ndh,64.0)*0.32+pow(ndh,14.0)*0.06)*ocean*smoothstep(0.0,0.18,ndl);"
        "Lground+=albedo*(2.05*diff*tSunG+skyFill)+vec3(1.12,1.04,0.92)*spec*tSunG;}"
        /* Skip 8K nightmap fetch on pure day hemisphere (ndl >= 0.25). */
        "if(ndl<0.25){"
        "vec3 nSrgb=texture2D(nightmap,texcoord).rgb;"
        "vec3 nLin=pow(max(nSrgb,vec3(0.0)),vec3(2.2));"
        "float lum=dot(nSrgb,vec3(0.299,0.587,0.114));"
        "float lights=pow(clamp(lum,0.0,1.0),1.45)*(0.35+0.65*smoothstep(-0.02,0.10,nSrgb.r-nSrgb.b));"
        "float nightW=1.0-smoothstep(-0.06,0.16,ndl);"
        "float lightW=(1.0-smoothstep(0.04,0.24,ndl))*smoothstep(0.03,0.16,zSurf);"
        "Lground+=nLin*(1.0-lights)*0.07*nightW+nLin*lights*4.0*lightW;}"
        /* Physical single-scattering raymarch through the atmosphere shell above the ground.
           Skip where excess grazing airFrac is negligible (< 0.002), and skip solar LUT
           lookups on deep-night rays where mu <= -0.36 everywhere along the segment. */
        "float airFrac=pow(clamp(1.0-zSurf,0.0,1.0),1.85);"
        "vec3 total=Lground;"
        "if(airFrac>0.002){"
        "float zIn=sqrt(max(ATMO_R*ATMO_R-r2,0.0));"
        "float seg=zIn-zSurf;"
        "float ds=seg*0.25;"
        "float odR=0.0,odM=0.0,odO=0.0;"
        "vec3 scatR=vec3(0.0),scatM=vec3(0.0);"
        "bool litRay=(ndl+max(L.z,0.0)*seg)>-0.36;"
        "for(int i=0;i<4;i++){"
        "float z=zIn-(float(i)+0.5)*ds;"
        "float rp=sqrt(r2+z*z);float h=max(rp-1.0,0.0);"
        "float hR=exp(-h/H_R)*ds;float hM=exp(-h/H_M)*ds;"
        "float hO=max(0.0,1.0-abs(h-0.015)/0.012)*ds;"
        "if(litRay){"
        "float midR=odR+0.5*hR;float midM=odM+0.5*hM;float midO=odO+0.5*hO;"
        "vec3 tView=exp(-(BETA_R*midR+vec3(BETA_M*1.12*midM)+BETA_O*midO));"
        "float mu=(dot(p,L.xy)+z*L.z)/rp;"
        "vec3 tTot=tView*sun_trans(rp,mu);"
        "scatR+=tTot*hR;scatM+=tTot*hM;}"
        "odR+=hR;odM+=hM;odO+=hO;}"
        "vec3 Tview=exp(-(BETA_R*odR+vec3(BETA_M*1.12*odM)+BETA_O*odO));"
        "vec3 Latmo=litRay?13.5*(scatR*BETA_R*phase_rm.x+scatM*BETA_M*phase_rm.y):vec3(0.0);"
        "vec3 TviewEff=mix(vec3(1.0),Tview,airFrac);"
        "total=Lground*TviewEff+Latmo*airFrac;}"
        "gl_FragColor=vec4(tonemap(total),edgeA);}");
    atmo_program = program(
        "attribute vec2 position;uniform vec2 screen,center;uniform float radius;varying vec2 p;"
        "void main(){p=position;vec2 s=center+radius*vec2(position.x,-position.y);"
        "gl_Position=vec4(s.x/screen.x*2.0-1.0,1.0-s.y/screen.y*2.0,0.0,1.0);}",
        ATMO_GLSL_COMMON
        "uniform vec3 sun_view;uniform vec2 phase_rm;varying vec2 p;void main(){"
        "float rRaw=length(p);if(rRaw>=ATMO_R)discard;"
        "float rEff=max(rRaw,1.0001);"
        "vec2 pEff=p*(rEff/max(rRaw,1e-5));"
        "float r2=rEff*rEff;"
        "float zIn=sqrt(max(ATMO_R*ATMO_R-r2,0.0));"
        "vec3 L=sun_view;"
        "float pDotL=dot(pEff,L.xy);"
        "bool litRay=(pDotL+abs(L.z)*zIn)>-0.36;"
        "float odR=0.0,odM=0.0,odO=0.0;"
        "vec3 scatR=vec3(0.0),scatM=vec3(0.0);"
        "if(litRay){"
        "float ds=(2.0*zIn)*0.125;"
        "for(int i=0;i<8;i++){"
        "float z=zIn-(float(i)+0.5)*ds;"
        "float rp=sqrt(r2+z*z);float h=max(rp-1.0,0.0);"
        "float hR=exp(-h/H_R)*ds;float hM=exp(-h/H_M)*ds;"
        "float hO=max(0.0,1.0-abs(h-0.015)/0.012)*ds;"
        "float midR=odR+0.5*hR;float midM=odM+0.5*hM;float midO=odO+0.5*hO;"
        "vec3 tView=exp(-(BETA_R*midR+vec3(BETA_M*1.12*midM)+BETA_O*midO));"
        "vec3 tTot=tView*sun_trans(rp,(pDotL+z*L.z)/rp);"
        "scatR+=tTot*hR;scatM+=tTot*hM;"
        "odR+=hR;odM+=hM;odO+=hO;}"
        "}else{"
        "float ds=zIn*0.5;"
        "for(int i=0;i<2;i++){"
        "float z=zIn-(float(i)+0.5)*ds;"
        "float rp=sqrt(r2+z*z);float h=max(rp-1.0,0.0);"
        "odR+=2.0*exp(-h/H_R)*ds;odM+=2.0*exp(-h/H_M)*ds;"
        "odO+=2.0*max(0.0,1.0-abs(h-0.015)/0.012)*ds;}}"
        "vec3 Tview=exp(-(BETA_R*odR+vec3(BETA_M*1.12*odM)+BETA_O*odO));"
        "vec3 rgb=litRay?tonemap(13.5*(scatR*BETA_R*phase_rm.x+scatM*BETA_M*phase_rm.y)):vec3(0.0);"
        "float occ=clamp(1.0-dot(Tview,vec3(0.30,0.50,0.20)),0.0,1.0);"
        "float a=max(occ*0.92,max(rgb.r,max(rgb.g,rgb.b)));"
        "gl_FragColor=vec4(rgb,clamp(a,0.0,1.0));}");
    /* Static GPU point-sprite shader for the full 7,000+ Starlink constellation with
       angle-dependent solar reflection/glints to keep the limb clean and uncluttered:
       position = orbit_a (vec3), uv = orbit_b (vec3), color = (phase, omega, size, is_train). */
    sat_program = program(
        "attribute vec3 position;attribute vec3 uv;attribute vec4 color;"
        "uniform vec2 screen,center;uniform float radius,sim_now,px_scale,pass_front;"
        "uniform vec4 rot;uniform vec3 sun,sun_view;"
        "varying float v_alpha;varying float v_glint;"
        "void main(){"
        "float u=color.x+sim_now*color.y;"
        "float cu=cos(u),su=sin(u);"
        "vec3 pos=cu*position+su*uv;"
        "float x1=pos.x*rot.x-pos.z*rot.y;float z1=pos.x*rot.y+pos.z*rot.x;"
        "float y2=pos.y*rot.z-z1*rot.w;float z2=pos.y*rot.w+z1*rot.z;"
        "float front=step(0.0,z2);"
        "if(abs(front-pass_front)>.5||(pass_front<.5&&(x1*x1+y2*y2)<.94*.94)){"
        "gl_Position=vec4(2.0,2.0,0.0,1.0);gl_PointSize=0.0;v_alpha=0.0;v_glint=0.0;return;}"
        /* Strict Earth cylindrical shadow */
        "float along=dot(pos,sun);float sunlit=1.0;"
        "if(along<0.0){float perp=length(pos-sun*along);sunlit=smoothstep(1.002,1.032,perp);}"
        /* Suppress satellites over Earth's night side (where city lights glow) so they
           only sparkle over sunlit regions or off the limb against black space. */
        "float discR=length(vec2(x1,y2));"
        "float offDisc=smoothstep(0.98,1.03,discR);"
        "float groundNdl=along/max(length(pos),1e-5);"
        "float overDay=smoothstep(0.04,0.26,groundNdl);"
        "float regionOk=max(overDay,offDisc);"
        "if(sunlit*regionOk<0.02){"
        "gl_Position=vec4(2.0,2.0,0.0,1.0);gl_PointSize=0.0;v_alpha=0.0;v_glint=0.0;return;}"
        /* Satellite solar-panel / nadir-chassis normal in view space */
        "vec3 rad=normalize(pos);"
        "vec3 tang=normalize(-su*position+cu*uv);"
        "vec3 pnorm=normalize(cross(position,uv));"
        "float h1=fract(sin(color.x*127.1+position.x*311.7+uv.y*74.7)*43758.5453);"
        "float h2=fract(sin(color.x*269.5+uv.x*183.3+position.z*91.1)*43758.5453);"
        "float cantT=(h1-.5)*2.1;float cantN=(h2-.5)*1.7;"
        "vec3 panel=normalize(rad+cantT*tang+cantN*pnorm);"
        "float px1=panel.x*rot.x-panel.z*rot.y;float pz1=panel.x*rot.y+panel.z*rot.x;"
        "float py2=panel.y*rot.z-pz1*rot.w;float pz2=panel.y*rot.w+pz1*rot.z;"
        "vec3 pV=normalize(vec3(px1,py2,pz2));"
        "vec3 rV=normalize(vec3(x1,y2,z2));"
        /* Conservative specular solar glints so satellites sparkle cleanly without noise */
        "vec3 hv=sun_view+vec3(0.0,0.0,1.0);"
        "vec3 H=length(hv)>.05?normalize(hv):vec3(0.0,1.0,0.0);"
        "float specPanel=pow(max(dot(pV,H),0.0),24.0);"
        "float flare=pow(max(dot(pV,H),0.0),56.0);"
        "float specNadir=pow(max(dot(rV,H),0.0),14.0);"
        "float glint=clamp(specPanel*1.05+specNadir*.16+flare*1.05,0.0,1.5);"
        "float limbCalm=pass_front<.5?.14:smoothstep(.02,.45,z2);"
        "float train=color.w;"
        "float vis=(glint*(.62+.38*limbCalm)+train*(.42+.42*glint))*sunlit*regionOk;"
        "if(vis<.09){"
        "gl_Position=vec4(2.0,2.0,0.0,1.0);gl_PointSize=0.0;v_alpha=0.0;v_glint=0.0;return;}"
        "vec2 s=center+radius*vec2(x1,-y2);"
        "gl_Position=vec4(s.x/screen.x*2.0-1.0,1.0-s.y/screen.y*2.0,0.0,1.0);"
        "v_alpha=clamp(vis,0.0,1.0);"
        "v_glint=clamp(glint*.80+flare*.75+train*.40,0.0,1.0);"
        "float sz=color.z*(.70+.55*v_glint+.38*flare);"
        "gl_PointSize=max(1.3,sz*px_scale);}",
        "precision mediump float;varying float v_alpha;varying float v_glint;void main(){"
        "float d=length(gl_PointCoord-vec2(.5))*2.0;if(d>1.0)discard;"
        "float core=smoothstep(.52,.08,d);float halo=exp(-d*d*4.8)*(.18+.32*v_glint);"
        "float a=(core*.78+halo)*v_alpha;"
        "vec3 dimCol=vec3(.48,.76,.98);vec3 glintCol=vec3(.96,.98,1.0);"
        "vec3 col=mix(dimCol,glintCol,clamp(core*.55+v_glint*.65,0.0,1.0));"
        "gl_FragColor=vec4(col,clamp(a,0.0,1.0));}");
    sprite_program = program(
        "attribute vec2 position,uv;attribute vec4 color;attribute float sharpening;"
        "uniform vec2 screen;varying vec2 texcoord;varying vec4 tint;varying float "
        "sharpness;void "
        "main(){gl_Position=vec4(position.x/screen.x*2.0-1.0,1.0-position.y/"
        "screen.y*2.0,0.0,1.0);texcoord=uv;tint=color;sharpness=sharpening;}",
        "precision mediump float;uniform sampler2D atlas;varying vec2 texcoord;varying "
        "vec4 tint;varying float sharpness;void main(){vec4 sample=texture2D(atlas,texcoord);float "
        "isFont=1.0-step(.75,texcoord.x);float crisp=smoothstep(.12,.82,sample.a);float "
        "alpha=mix(sample.a,crisp,isFont*sharpness);gl_FragColor=vec4(sample.rgb*tint.rgb,"
        "alpha*tint.a);}");
    enum { NX = 128, NY = 64 };
    float vertices[(NX + 1) * (NY + 1) * 5];
    unsigned short tris[NX * NY * 6];
    int v = 0, t = 0;
    for (int y = 0; y <= NY; y++) {
        double lat = PI / 2 - PI * y / NY;
        for (int x = 0; x <= NX; x++) {
            double lon = 2 * PI * x / NX;
            vertices[v++] = cos(lat) * sin(lon);
            vertices[v++] = sin(lat);
            vertices[v++] = cos(lat) * cos(lon);
            vertices[v++] = (float)x / NX;
            vertices[v++] = (float)y / NY;
        }
    }
    for (int y = 0; y < NY; y++)
        for (int x = 0; x < NX; x++) {
            unsigned short a = y * (NX + 1) + x, b = a + NX + 1;
            tris[t++] = a;
            tris[t++] = b;
            tris[t++] = a + 1;
            tris[t++] = a + 1;
            tris[t++] = b;
            tris[t++] = b + 1;
        }
    earth_indices = t;
    glGenBuffers(1, &earth_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, earth_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices, GL_STATIC_DRAW);
    glGenBuffers(1, &earth_ibo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, earth_ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof tris, tris, GL_STATIC_DRAW);
    /* Thin static GPU annulus ring for the outer atmospheric limb: zero CPU work
       per frame and avoids shading Earth's interior pixels. */
    enum { ATMO_SEGS = 160 };
    float atmo_verts[(ATMO_SEGS + 1) * 4];
    for (int i = 0; i <= ATMO_SEGS; i++) {
        double a = 2.0 * PI * i / ATMO_SEGS;
        float ca = cos(a), sa = sin(a);
        atmo_verts[i * 4 + 0] = 0.990f * ca;
        atmo_verts[i * 4 + 1] = 0.990f * sa;
        atmo_verts[i * 4 + 2] = 1.052f * ca;
        atmo_verts[i * 4 + 3] = 1.052f * sa;
    }
    atmo_vertices = (ATMO_SEGS + 1) * 2;
    glGenBuffers(1, &atmo_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, atmo_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof atmo_verts, atmo_verts, GL_STATIC_DRAW);
    /* Upload static orbital elements for all Starlink satellites once to GPU memory. */
    float *sat_gpu = malloc((size_t)starlink_count * 10 * sizeof(float));
    if (!sat_gpu)
        die("Out of memory");
    for (int i = 0; i < starlink_count; i++) {
        const StarlinkSat *s = &starlinks[i];
        float *p = sat_gpu + i * 10;
        p[0] = (float)(s->r * s->so);
        p[1] = 0.0f;
        p[2] = (float)(s->r * s->co);
        p[3] = (float)(s->r * s->ci * s->co);
        p[4] = (float)(s->r * s->si);
        p[5] = (float)(-s->r * s->ci * s->so);
        p[6] = (float)s->phase;
        p[7] = (float)s->omega;
        p[8] = s->size;
        p[9] = (float)s->is_train;
    }
    glGenBuffers(1, &sat_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, sat_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(starlink_count * 10 * sizeof(float)), sat_gpu,
                 GL_STATIC_DRAW);
    free(sat_gpu);
    glGenBuffers(1, &sprite_vbo);
    textures[0] = texture("8k_earth_daymap.png");
    textures[1] = texture("8k_earth_nightmap.png");
    textures[2] = texture("atlas.png");
    textures[3] = build_atmo_lut();
    u_earth.screen = glGetUniformLocation(earth_program, "screen");
    u_earth.center = glGetUniformLocation(earth_program, "center");
    u_earth.radius = glGetUniformLocation(earth_program, "radius");
    u_earth.cam = glGetUniformLocation(earth_program, "cam");
    u_earth.tilt = glGetUniformLocation(earth_program, "tilt");
    u_earth.sun = glGetUniformLocation(earth_program, "sun");
    u_earth.sun_view = glGetUniformLocation(earth_program, "sun_view");
    u_earth.sun_half = glGetUniformLocation(earth_program, "sun_half");
    u_earth.phase_rm = glGetUniformLocation(earth_program, "phase_rm");
    u_earth.daymap = glGetUniformLocation(earth_program, "daymap");
    u_earth.nightmap = glGetUniformLocation(earth_program, "nightmap");
    u_earth.atmo_lut = glGetUniformLocation(earth_program, "atmo_lut");
    u_atmo.screen = glGetUniformLocation(atmo_program, "screen");
    u_atmo.center = glGetUniformLocation(atmo_program, "center");
    u_atmo.radius = glGetUniformLocation(atmo_program, "radius");
    u_atmo.sun_view = glGetUniformLocation(atmo_program, "sun_view");
    u_atmo.phase_rm = glGetUniformLocation(atmo_program, "phase_rm");
    u_atmo.atmo_lut = glGetUniformLocation(atmo_program, "atmo_lut");
    u_sat.screen = glGetUniformLocation(sat_program, "screen");
    u_sat.center = glGetUniformLocation(sat_program, "center");
    u_sat.radius = glGetUniformLocation(sat_program, "radius");
    u_sat.sim_now = glGetUniformLocation(sat_program, "sim_now");
    u_sat.px_scale = glGetUniformLocation(sat_program, "px_scale");
    u_sat.pass_front = glGetUniformLocation(sat_program, "pass_front");
    u_sat.rot = glGetUniformLocation(sat_program, "rot");
    u_sat.sun = glGetUniformLocation(sat_program, "sun");
    u_sat.sun_view = glGetUniformLocation(sat_program, "sun_view");
    u_sprite.screen = glGetUniformLocation(sprite_program, "screen");
    u_sprite.atlas = glGetUniformLocation(sprite_program, "atlas");
    fprintf(stderr, "GPU: %s / %s; %.1f fps, buffer scale %.2f (%ldx%ld)\n",
            glGetString(GL_VENDOR), glGetString(GL_RENDERER), fps, render_scale,
            lround(width * render_scale), lround(height * render_scale));
}
static void quad(float x, float y, float w, float h, float u0, float v0, float u1, float v1,
                 float r, float g, float b, float a, float sharpening) {
    if (sprite_count + 6 > MAX_VERTICES)
        die("sprite capacity exceeded");
    Sprite q[4] = {{x, y, u0, v0, r, g, b, a, sharpening},
                   {x + w, y, u1, v0, r, g, b, a, sharpening},
                   {x + w, y + h, u1, v1, r, g, b, a, sharpening},
                   {x, y + h, u0, v1, r, g, b, a, sharpening}};
    int order[] = {0, 1, 2, 0, 2, 3};
    for (int i = 0; i < 6; i++)
        sprites[sprite_count++] = q[order[i]];
}
static float text_width(int font, const char *s, float size) {
    float result = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        result += (glyphs[font][*p][4] + 1) * size / font_heights[font];
    return result;
}
static void text(int font, const char *s, float x, float y, float size, float r, float g, float b,
                 float a) {
    float scale = size / font_heights[font];
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        const float *v = glyphs[font][*p];
        if (v[2] > v[0])
            quad(x, y, (v[2] - v[0]) * atlas_w * scale, (v[3] - v[1]) * atlas_h * scale, v[0], v[1],
                 v[2], v[3], r, g, b, a, font == 1 ? .45f : 1.f);
        x += (v[4] + 1) * scale;
    }
}
static void glow(float x, float y, float size, float r, float g, float b, float a) {
    quad(x - size, y - size, size * 2, size * 2, .7505, .002, .8745, .498, r, g, b, a, 0);
}
static void eval_sat_view(const StarlinkSat *s, float cos_cam, float sin_cam, float cos_tilt,
                          float sin_tilt, const float sun[3], SatView *v) {
    double px, py, pz, tx, ty, tz;
    starlink_state(s, now, &px, &py, &pz, &tx, &ty, &tz);
    double x1 = px * cos_cam - pz * sin_cam;
    double z1 = px * sin_cam + pz * cos_cam;
    double y2 = py * cos_tilt - z1 * sin_tilt;
    double z2 = py * sin_tilt + z1 * cos_tilt;
    double along = px * sun[0] + py * sun[1] + pz * sun[2];
    float sunlit = 1.0f;
    if (along < 0) {
        float perp = (float)sqrt(fmax(0.0, s->r * s->r - along * along));
        sunlit = clampf((perp - 1.002f) / 0.030f, 0.0f, 1.0f);
    }
    v->x1 = (float)x1;
    v->y2 = (float)y2;
    v->z2 = (float)z2;
    v->sx = cx + radius * v->x1;
    v->sy = cy - radius * v->y2;
    v->lit = 0.10f + 0.90f * sunlit;
    v->sunlit = sunlit > 0.35f;
    v->ground_ndl = (float)(along / s->r);
    v->lat_deg = (float)(asin(clampf((float)(py / s->r), -1.0f, 1.0f)) * 180.0 / PI);
    v->lon_deg = (float)(atan2(px, pz) * 180.0 / PI);
}
static void update_starlink(float cos_cam, float sin_cam, float cos_tilt, float sin_tilt,
                            const float sun[3], float scale) {
    /* Only acquire a new satellite once the previous top row has drifted past a full
       row height, so the left list glides smoothly with zero downward nudge. */
    float top_now = height * .065f;
    float step_now = 72.0f * scale;
    int slot_clear = (sat_history_count == 0) || (sat_list_target[0] >= top_now + step_now);
    double min_gap = sat_history_count == 0 ? 0.25 : 4.8;
    if (slot_clear && now - sat_last_trigger >= min_gap && starlink_count > 0) {
        int best = -1;
        float best_score = -1e9f;
        /* Sample across the fleet with a coprime stride so all shells appear evenly,
           preferring sunlit satellites over the day hemisphere so pings never clash
           with night city lights. */
        for (int step = 0; step < starlink_count; step++) {
            int i = (sat_scan_cursor + step * 1013) % starlink_count;
            StarlinkSat *s = &starlinks[i];
            if (now - s->last_listed < 120.0)
                continue;
            SatView v;
            eval_sat_view(s, cos_cam, sin_cam, cos_tilt, sin_tilt, sun, &v);
            if (v.z2 > 0.28f && v.x1 > -0.72f && v.x1 < 0.65f) {
                float over_day = v.ground_ndl > 0.12f ? 2.5f : 0.0f;
                float left_pref = -fabsf(v.x1 - (-0.45f)) * 1.1f;
                float score = (v.sunlit ? 1.5f : 0.0f) + over_day + left_pref +
                              (s->is_train ? 0.35f : 0.0f) - fabsf(v.y2) * 0.4f;
                if (score > best_score) {
                    best_score = score;
                    best = i;
                    if (best_score > 3.75f && step > 220)
                        break;
                }
            }
        }
        sat_scan_cursor = (sat_scan_cursor + 173) % starlink_count;
        if (best >= 0) {
            StarlinkSat *s = &starlinks[best];
            s->born = now;
            s->last_listed = now;
            sat_last_trigger = now;
            if (sat_history_count == MAX_SAT_HISTORY)
                sat_history_count--;
            memmove(sat_history + 1, sat_history, sat_history_count * sizeof(int));
            memmove(sat_history_born + 1, sat_history_born, sat_history_count * sizeof(double));
            memmove(sat_list_y + 1, sat_list_y, sat_history_count * sizeof(float));
            memmove(sat_list_target + 1, sat_list_target, sat_history_count * sizeof(float));
            sat_history[0] = best;
            sat_history_born[0] = now;
            sat_list_y[0] = sat_list_target[0] = top_now;
            sat_history_count++;
        }
    }
    /* Refresh live telemetry only for the <= 14 satellites currently shown on the left list. */
    int active = sat_history_count < 14 ? sat_history_count : 14;
    for (int k = 0; k < active; k++) {
        StarlinkSat *s = &starlinks[sat_history[k]];
        eval_sat_view(s, cos_cam, sin_cam, cos_tilt, sin_tilt, sun, &sat_hist_views[k]);
        if (s->born >= 0 && (now - s->born > 6.5 || sat_hist_views[k].z2 < 0.10f))
            s->born = -1.0;
    }
}
static void draw_satellites(int front_pass, float cos_cam, float sin_cam, float cos_tilt,
                            float sin_tilt, const float sun[3], float sun_vx, float sun_vy,
                            float sun_vz, float scale, GLenum dst_blend) {
    if (!starlink_count)
        return;
    glUseProgram(sat_program);
    glUniform2f(u_sat.screen, width, height);
    glUniform2f(u_sat.center, cx, cy);
    glUniform1f(u_sat.radius, radius);
    glUniform1f(u_sat.sim_now, (float)now);
    glUniform1f(u_sat.px_scale, scale * (float)render_scale);
    glUniform1f(u_sat.pass_front, front_pass ? 1.0f : 0.0f);
    glUniform4f(u_sat.rot, cos_cam, sin_cam, cos_tilt, sin_tilt);
    glUniform3fv(u_sat.sun, 1, sun);
    glUniform3f(u_sat.sun_view, sun_vx, sun_vy, sun_vz);
    glBindBuffer(GL_ARRAY_BUFFER, sat_vbo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnableVertexAttribArray(2);
    glDisableVertexAttribArray(3);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 10 * sizeof(float), (void *)0);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 10 * sizeof(float), (void *)(3 * sizeof(float)));
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 10 * sizeof(float), (void *)(6 * sizeof(float)));
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, dst_blend);
    glDrawArrays(GL_POINTS, 0, starlink_count);
}
static void emit_sat_highlights(float scale) {
    int active = sat_history_count < 14 ? sat_history_count : 14;
    for (int k = 0; k < active; k++) {
        const StarlinkSat *s = &starlinks[sat_history[k]];
        const SatView *v = &sat_hist_views[k];
        if (s->born < 0 || v->z2 <= 0.14f || !v->sunlit || v->ground_ndl < 0.08f)
            continue;
        double age = now - s->born;
        if (age < 3.0) {
            float fade = clampf(age / 0.25f, 0.0f, 1.0f) * clampf((3.0f - age) / 1.1f, 0.0f, 1.0f);
            glow(v->sx, v->sy, 18.0f * scale, 0.42f, 0.84f, 1.0f, 0.72f * fade);
            glow(v->sx, v->sy, 6.5f * scale, 0.92f, 0.98f, 1.0f, 0.85f * fade);
        }
        if (age < 5.5) {
            float a = clampf(age / 0.35f, 0.0f, 1.0f) * clampf((5.5f - age) / 1.4f, 0.0f, 1.0f);
            float lsize = 14.5f * scale;
            text(0, s->name, v->sx + 9.0f * scale, v->sy - 8.5f * scale, lsize, 0.76f, 0.93f, 1.0f,
                 0.88f * a);
        }
    }
}
static int project(City *c, float *x, float *y) {
    double xx = cos(c->lat) * sin(c->lon - cam), z = cos(c->lat) * cos(c->lon - cam),
           yy = sin(c->lat) * cos(tilt) - z * sin(tilt);
    z = sin(c->lat) * sin(tilt) + z * cos(tilt);
    *x = cx + radius * xx;
    *y = cy - radius * yy;
    return z > .12;
}
static void load_cities(void) {
    char path[8192];
    snprintf(path, sizeof path, "%s/cities.tsv", assets);
    FILE *f = fopen(path, "r");
    if (!f)
        die("assets/cities.tsv missing; run make assets");
    char *line = NULL;
    size_t cap = 0;
    while (getline(&line, &cap, f) > 0) {
        if (line[0] == '#' || line[0] == '\n')
            continue;
        line[strcspn(line, "\r\n")] = 0;
        gchar **p = g_strsplit(line, "\t", -1);
        if (g_strv_length(p) < 6 || city_count >= MAX_CITIES)
            die("Invalid city table");
        City *c = &cities[city_count++];
        c->name = g_strdup(p[0]);
        c->country = g_strdup(p[1]);
        c->population = g_ascii_strtod(p[2], NULL);
        c->lat = g_ascii_strtod(p[3], NULL) * PI / 180;
        c->lon = g_ascii_strtod(p[4], NULL) * PI / 180;
        c->tz = g_time_zone_new_identifier(p[5]);
        c->born = -1;
        c->previous_position = NAN;
        if (!c->tz)
            die("Invalid IANA timezone");
        g_strfreev(p);
    }
    free(line);
    fclose(f);
    if (!city_count)
        die("Empty city table");
}
static void load_stars(void) {
    /* Deterministic synthetic 3D celestial sphere: uniform on the unit sphere,
       redistributable and stable across launches. */
    unsigned int state = 0x5eed1234u;
    for (int i = 0; i < 4800; i++) {
        state = state * 1664525u + 1013904223u;
        double ra_rad = (state >> 8) * (2.0 * PI / 16777216.0);
        state = state * 1664525u + 1013904223u;
        double sin_dec = (state >> 8) * (2.0 / 16777216.0) - 1.0;
        double cos_dec = sqrt(fmax(0.0, 1.0 - sin_dec * sin_dec));
        Star *s = &stars[star_count++];
        s->x = cos_dec * sin(ra_rad);
        s->y = sin_dec;
        s->z = cos_dec * cos(ra_rad);
        state = state * 1664525u + 1013904223u;
        double u = (state >> 8) * (1.0 / 16777216.0);
        s->magnitude = (float)(2.95 * pow(u, 0.32));
        state = state * 1664525u + 1013904223u;
        int bv = (int)((state >> 24) * (185.f / 255.f)) - 35;
        if (bv < -35) {
            s->r = .7f;
            s->g = .8f;
            s->b = 1;
        } else if (bv < 15) {
            float t = (bv + 35) / 50.f;
            s->r = .7f + .3f * t;
            s->g = .8f + .2f * t;
            s->b = 1;
        } else if (bv < 60) {
            float t = (bv - 15) / 45.f;
            s->r = 1;
            s->g = 1;
            s->b = 1 - .3f * t;
        } else if (bv < 135) {
            float t = (bv - 60) / 75.f;
            s->r = 1;
            s->g = 1 - .2f * t;
            s->b = .7f;
        } else {
            s->r = 1;
            s->g = .8f;
            s->b = .7f;
        }
        s->alpha = fminf(1, powf(1.2f, 3 - s->magnitude * 2));
    }
}
static void clock_text(GDateTime *utc, GTimeZone *tz, char out[16]) {
    GDateTime *local = g_date_time_to_timezone(utc, tz);
    snprintf(out, 16, "%02d:%02d:%02d", g_date_time_get_hour(local), g_date_time_get_minute(local),
             g_date_time_get_second(local));
    g_date_time_unref(local);
}
static void draw_sprites(GLenum dst_blend) {
    if (!sprite_count)
        return;
    glUseProgram(sprite_program);
    glUniform2f(u_sprite.screen, width, height);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, textures[2]);
    glUniform1i(u_sprite.atlas, 0);
    glBindBuffer(GL_ARRAY_BUFFER, sprite_vbo);
    glBufferData(GL_ARRAY_BUFFER, sprite_count * sizeof(Sprite), sprites, GL_STREAM_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Sprite), (void *)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Sprite), (void *)(2 * sizeof(float)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(Sprite), (void *)(4 * sizeof(float)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, sizeof(Sprite), (void *)(8 * sizeof(float)));
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, dst_blend);
    glDrawArrays(GL_TRIANGLES, 0, sprite_count);
}
static void scene(void) {
    double t = monotime();
    if (prev_frame_mono >= 0) {
        double dt = t - prev_frame_mono;
        if (dt > 0)
            sim_time += fmin(dt, 0.25);
    }
    prev_frame_mono = t;
    now = sim_time;
    cam = fmod(20 * PI / 180 + now * 2 * PI / period, 2 * PI);
    cx = width * .5;
    cy = height * .51;
    radius = fmin(height * .445, width * .335);
    /* Longitude position makes the same relative boundary work at every latitude. */
    for (int i = 0; i < city_count; i++) {
        City *c = &cities[i];
        double longitude_position = sin(c->lon - cam);
        double facing = cos(c->lon - cam);
        if (isnan(c->previous_position)) {
            c->previous_position = longitude_position;
            continue;
        }
        if (c->born < 0 && facing > 0 && c->previous_position > .6 && longitude_position <= .6) {
            c->born = now;
            if (history_count > 0) {
                float top_now = height * .065f;
                float step_now = 108 * height / 1000.f;
                float shift = fmaxf(0, top_now + step_now - list_target[0]);
                for (int k = 0; k < history_count; k++)
                    list_target[k] += shift;
            }
            if (history_count == MAX_CITIES)
                history_count--;
            memmove(indices + 1, indices, history_count * sizeof(int));
            memmove(history_born + 1, history_born, history_count * sizeof(double));
            memmove(list_y + 1, list_y, history_count * sizeof(float));
            memmove(list_target + 1, list_target, history_count * sizeof(float));
            indices[0] = i;
            history_born[0] = now;
            list_y[0] = list_target[0] = height * .065f;
            history_count++;
        } else if (c->born >= 0 && (facing <= 0 || longitude_position < -.6)) {
            c->born = -1;
        }
        c->previous_position = longitude_position;
    }
    time_t timestamp = epoch ? epoch + (time_t)now : time(NULL);
    float sun[3];
    earth_sun_vector(timestamp, sun);
    double gmst = earth_gmst(timestamp);
    int bw = lround(width * render_scale), bh = lround(height * render_scale);
    glViewport(0, 0, bw, bh);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    float scale = height / 1000.f;
    /* Pass 1: 3D celestial sphere (stars + Sun) drawn before Earth so Earth's
       opaque silhouette occludes them pixel-accurately at the limb, and screen
       edges clip naturally without wrap popping. Stereographic projection matched
       to a 35-deg apparent Earth radius gives conformal shapes, realistic camera-
       orbit star speed, and keeps the Sun visible across all seasons. */
    sprite_count = 0;
    float sky_f = radius / (2.0f * tanf(35.0f * (float)PI / 360.0f));
    float cos_tilt = cosf(tilt), sin_tilt = sinf(tilt);
    float sky_cam = (float)(cam + gmst);
    float cos_sky = cosf(sky_cam), sin_sky = sinf(sky_cam);
    float cos_cam = cosf(cam), sin_cam = sinf(cam);
    float sun_x1 = sun[0] * cos_cam - sun[2] * sin_cam;
    float sun_z1 = sun[0] * sin_cam + sun[2] * cos_cam;
    float sun_y2 = sun[1] * cos_tilt - sun_z1 * sin_tilt;
    float sun_z2 = sun[1] * sin_tilt + sun_z1 * cos_tilt;
    int sun_visible = 0;
    float sun_sx = 0, sun_sy = 0, sun_outer = 125.0f * scale;
    if (sun_z2 < 0.5f) {
        float k = (2.0f * sky_f) / (1.0f - sun_z2);
        sun_sx = cx + k * sun_x1;
        sun_sy = cy - k * sun_y2;
        if (sun_sx + sun_outer >= 0 && sun_sx - sun_outer <= width && sun_sy + sun_outer >= 0 &&
            sun_sy - sun_outer <= height)
            sun_visible = 1;
    }
    for (int i = 0; i < star_count; i++) {
        Star *s = &stars[i];
        if (s->magnitude > 2.95f)
            continue;
        float x1 = s->x * cos_sky - s->z * sin_sky;
        float z1 = s->x * sin_sky + s->z * cos_sky;
        float y2 = s->y * cos_tilt - z1 * sin_tilt;
        float z2 = s->y * sin_tilt + z1 * cos_tilt;
        if (z2 > 0.5f)
            continue;
        float k = (2.0f * sky_f) / (1.0f - z2);
        float sx = cx + k * x1;
        float sy = cy - k * y2;
        float point_size = fmaxf(1.1f, 3.8f - s->magnitude * 0.85f) * scale;
        float half = point_size * 0.5f;
        if (sx + half < 0 || sx - half > width || sy + half < 0 || sy - half > height)
            continue;
        float inner_r = radius - half - 4.0f;
        float dx = sx - cx, dy = sy - cy;
        if (inner_r > 0 && dx * dx + dy * dy < inner_r * inner_r)
            continue;
        float alpha = s->alpha;
        if (sun_visible) {
            float d_sun = hypotf(sx - sun_sx, sy - sun_sy);
            alpha *= clampf((d_sun - 18.0f * scale) / (55.0f * scale), 0.0f, 1.0f);
            if (alpha <= 0.01f)
                continue;
        }
        quad(sx - half, sy - half, point_size, point_size, .8755, .002, .90575, .123, s->r, s->g,
             s->b, alpha, 0);
    }
    if (sun_visible) {
        glow(sun_sx, sun_sy, sun_outer, 1.0f, 0.70f, 0.30f, 0.24f);
        glow(sun_sx, sun_sy, 52.0f * scale, 1.0f, 0.84f, 0.50f, 0.50f);
        glow(sun_sx, sun_sy, 22.0f * scale, 1.0f, 0.95f, 0.80f, 0.78f);
        float disc = 12.0f * scale;
        quad(sun_sx - disc * 0.5f, sun_sy - disc * 0.5f, disc, disc, .8755, .002, .90575, .123,
             1.0f, 0.99f, 0.95f, 1.0f, 0);
    }
    update_starlink(cos_cam, sin_cam, cos_tilt, sin_tilt, sun, scale);
    draw_sprites(GL_ONE);
    draw_satellites(0, cos_cam, sin_cam, cos_tilt, sin_tilt, sun, sun_x1, sun_y2, sun_z2, scale,
                    GL_ONE);
    /* Hoist frame-constant normalized Sun direction, ocean specular half-vector,
       and Rayleigh/Mie phase functions out of both atmosphere fragment shaders. */
    float sun_len = sqrtf(sun_x1 * sun_x1 + sun_y2 * sun_y2 + sun_z2 * sun_z2);
    float lx = sun_len > 1e-5f ? sun_x1 / sun_len : 0.0f;
    float ly = sun_len > 1e-5f ? sun_y2 / sun_len : 0.0f;
    float lz = sun_len > 1e-5f ? sun_z2 / sun_len : 1.0f;
    float hvx = lx, hvy = ly, hvz = lz + 1.0f;
    float hv_len = sqrtf(hvx * hvx + hvy * hvy + hvz * hvz);
    float hx = hv_len > 0.05f ? hvx / hv_len : 0.0f;
    float hy = hv_len > 0.05f ? hvy / hv_len : 1.0f;
    float hz = hv_len > 0.05f ? hvz / hv_len : 0.0f;
    float cosT = -lz;
    float phR = 0.0596831f * (1.0f + cosT * cosT);
    const float g_mie = 0.80f;
    float phM = (1.0f - g_mie * g_mie) /
                (12.566371f * powf(fmaxf(1.0f + g_mie * g_mie - 2.0f * g_mie * cosT, 0.01f), 1.5f));
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, textures[3]);
    /* Pass 2A: Outer atmospheric limb (thin GPU annulus drawn BEFORE Earth so Earth's
       analytical 1.6-px limb AA blends seamlessly onto the tangent horizon with zero
       seam and zero double-glow; premultiplied blend physically dims stars behind air). */
    glUseProgram(atmo_program);
    glUniform2f(u_atmo.screen, width, height);
    glUniform2f(u_atmo.center, cx, cy);
    glUniform1f(u_atmo.radius, radius);
    glUniform3f(u_atmo.sun_view, lx, ly, lz);
    glUniform2f(u_atmo.phase_rm, phR, phM);
    glUniform1i(u_atmo.atmo_lut, 2);
    glBindBuffer(GL_ARRAY_BUFFER, atmo_vbo);
    glEnableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glDisableVertexAttribArray(3);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (void *)0);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, atmo_vertices);
    /* Pass 2B: Earth front hemisphere with physical Rayleigh/Mie/Ozone scattering and
       analytical anti-aliased limb edge over Pass 2A. Enable hardware back-face culling
       so back-hemisphere triangles are rejected before rasterization. */
    glUseProgram(earth_program);
    glUniform2f(u_earth.screen, width, height);
    glUniform2f(u_earth.center, cx, cy);
    glUniform1f(u_earth.radius, radius);
    glUniform1f(u_earth.cam, cam);
    glUniform1f(u_earth.tilt, tilt);
    glUniform3fv(u_earth.sun, 1, sun);
    glUniform3f(u_earth.sun_view, lx, ly, lz);
    glUniform3f(u_earth.sun_half, hx, hy, hz);
    glUniform2f(u_earth.phase_rm, phR, phM);
    for (int i = 0; i < 2; i++) {
        glActiveTexture(GL_TEXTURE0 + i);
        glBindTexture(GL_TEXTURE_2D, textures[i]);
    }
    glUniform1i(u_earth.daymap, 0);
    glUniform1i(u_earth.nightmap, 1);
    glUniform1i(u_earth.atmo_lut, 2);
    glBindBuffer(GL_ARRAY_BUFFER, earth_vbo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, earth_ibo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glDisableVertexAttribArray(2);
    glDisableVertexAttribArray(3);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *)0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 5 * sizeof(float), (void *)(3 * sizeof(float)));
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDrawElements(GL_TRIANGLES, earth_indices, GL_UNSIGNED_SHORT, 0);
    glDisable(GL_CULL_FACE);
    /* Pass 3: Foreground satellites (GPU, additive reflection) + overlays (highlights, cities, scrolling lists, clock). */
    draw_satellites(1, cos_cam, sin_cam, cos_tilt, sin_tilt, sun, sun_x1, sun_y2, sun_z2, scale,
                    GL_ONE);
    sprite_count = 0;
    emit_sat_highlights(scale);
    for (int i = 0; i < city_count; i++) {
        City *c = &cities[i];
        if (c->born < 0)
            continue;
        float x, y;
        if (!project(c, &x, &y))
            continue;
        double age = now - c->born;
        glow(x, y, 6.0 * scale, 1, .55, .06, 1);
        if (age < 3) {
            float fade = clampf(age / .25, 0, 1) * clampf((3 - age) / 1.0, 0, 1);
            glow(x, y, 25 * scale, 1, .58, .11, fade);
            glow(x, y, 8 * scale, 1, .92, .65, fade);
        }
        if (age < 10) {
            float a = clampf(age / .4, 0, 1) * clampf((10 - age) / 2, 0, 1);
            float size = 22 * scale;
            float tx = x + 13 * scale;
            text(0, c->name, tx, y - 13 * scale, size, 1, 1, 1, a);
        }
    }
    GDateTime *utc = NULL;
    if (timestamp != clock_cache_sec) {
        utc = g_date_time_new_from_unix_utc(timestamp);
        clock_text(utc, local_tz, local_clock_str);
        clock_cache_sec = timestamp;
    }
    float left = width * .82;
    left = roundf(left);
    float roll_speed = 21 * scale;
    double dt = list_prev_now < 0 ? 0 : fmin(now - list_prev_now, 0.25);
    list_prev_now = now;
    if (list_prev_h > 0 && list_prev_h != height) {
        float ratio = (float)height / list_prev_h;
        for (int k = 0; k < history_count; k++) {
            list_y[k] *= ratio;
            list_target[k] *= ratio;
        }
        for (int k = 0; k < sat_history_count; k++) {
            sat_list_y[k] *= ratio;
            sat_list_target[k] *= ratio;
        }
    }
    list_prev_h = height;
    float drift = roll_speed * dt;
    float push_limit = 180 * scale * dt;
    for (int k = 0; k < history_count; k++) {
        list_y[k] += drift;
        list_target[k] += drift;
        list_y[k] += fminf(fmaxf(0, list_target[k] - list_y[k]), push_limit);
    }
    float sat_drift = 16.5f * scale * dt;
    float sat_push_limit = 140.0f * scale * dt;
    for (int k = 0; k < sat_history_count; k++) {
        sat_list_y[k] += sat_drift;
        sat_list_target[k] += sat_drift;
        sat_list_y[k] += fminf(fmaxf(0, sat_list_target[k] - sat_list_y[k]), sat_push_limit);
    }
    /* Smaller scrolling Starlink telemetry list on the left edge of the screen. */
    float sat_left = roundf(24.0f * scale);
    float sat_max_w =
        fminf(width * 0.165f, fmaxf(120.0f * scale, cx - radius * 1.165f - sat_left - 8.0f * scale));
    for (int k = 0; k < sat_history_count && k < 14; k++) {
        int idx = sat_history[k];
        const StarlinkSat *s = &starlinks[idx];
        const SatView *v = &sat_hist_views[k];
        double list_age = fmax(0, now - sat_history_born[k]);
        float y = sat_list_y[k];
        float a = clampf(list_age / 1.0, 0, 1);
        if (y > height - 85 * scale || a <= 0)
            continue;
        char meta[48], pos[48];
        snprintf(meta, sizeof meta, "%s  %.0f km  %.1f deg", s->shell, s->alt_km, s->incl_deg);
        snprintf(pos, sizeof pos, "%.1f%c  %.1f%c  %s", fabsf(v->lat_deg),
                 v->lat_deg >= 0 ? 'N' : 'S', fabsf(v->lon_deg), v->lon_deg >= 0 ? 'E' : 'W',
                 v->sunlit ? "SUN" : "SHD");
        float widest = text_width(1, s->name, 1);
        widest = fmaxf(widest, text_width(1, meta, 1));
        widest = fmaxf(widest, text_width(1, pos, 1));
        float sz = fminf(16.5f * scale, sat_max_w / fmaxf(1, widest));
        const float cyan_r = .52f, cyan_g = .84f, cyan_b = .98f;
        const float sub_r = .40f, sub_g = .68f, sub_b = .84f;
        text(1, s->name, sat_left, y, sz, cyan_r, cyan_g, cyan_b,
             a * clampf((height - 85 * scale - y - sz) / (90 * scale), 0, 1));
        text(1, meta, sat_left, y + 19 * scale, sz, sub_r, sub_g, sub_b,
             a * clampf((height - 108 * scale - y) / (90 * scale), 0, 1));
        text(1, pos, sat_left, y + 38 * scale, sz, sub_r, sub_g, sub_b,
             a * clampf((height - 130 * scale - y) / (90 * scale), 0, 1));
    }
    for (int k = 0; k < history_count && k < 12; k++) {
        City *c = &cities[indices[k]];
        double list_age = fmax(0, now - history_born[k]);
        float y = list_y[k];
        float a = clampf(list_age / 1.0, 0, 1);
        if (y > height - 115 * scale)
            continue;
        if (a <= 0)
            continue;
        char country[160], pop[80];
        snprintf(country, sizeof country, "(%s)", c->country);
        snprintf(pop, sizeof pop, "Population: %.1f million", c->population);
        char *dot = strchr(pop, '.');
        if (dot)
            *dot = ',';
        if (utc || !c->clock_str[0]) {
            GDateTime *u = utc ? utc : g_date_time_new_from_unix_utc(timestamp);
            clock_text(u, c->tz, c->clock_str);
            if (!utc)
                g_date_time_unref(u);
        }
        float widest = text_width(1, c->name, 1);
        widest = fmaxf(widest, text_width(1, country, 1));
        widest = fmaxf(widest, text_width(1, pop, 1));
        widest = fmaxf(widest, text_width(1, c->clock_str, 1));
        float size = fminf(24 * scale, (width - left - 12 * scale) / fmaxf(1, widest));
        const float green_r = .55, green_g = .86, green_b = .30;
        text(1, c->name, left, y, size, green_r, green_g, green_b,
             a * clampf((height - 115 * scale - y - size) / (100 * scale), 0, 1));
        text(1, country, left, y + 26 * scale, size, green_r, green_g, green_b,
             a * clampf((height - 162 * scale - y) / (100 * scale), 0, 1));
        text(1, pop, left, y + 52 * scale, size, green_r, green_g, green_b,
             a * clampf((height - 185 * scale - y) / (100 * scale), 0, 1));
        text(1, c->clock_str, left, y + 78 * scale, size, green_r, green_g, green_b,
             a * clampf((height - 212 * scale - y) / (100 * scale), 0, 1));
    }
    if (utc)
        g_date_time_unref(utc);
    float size = 38 * scale;
    float clock_x = roundf(width - text_width(2, local_clock_str, size) - 24 * scale);
    text(2, local_clock_str, clock_x, roundf(height - 58 * scale), size, .83, .88, .96, 1);
    draw_sprites(GL_ONE_MINUS_SRC_ALPHA);
    frame_count++;
}
static void screenshot(void) {
    int w = lround(width * render_scale), h = lround(height * render_scale);
    unsigned char *p = malloc(w * h * 4), *flip = malloc(w * h * 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, p);
    for (int y = 0; y < h; y++)
        memcpy(flip + y * w * 4, p + (h - 1 - y) * w * 4, w * 4);
    png_image im = {
        .version = PNG_IMAGE_VERSION, .width = w, .height = h, .format = PNG_FORMAT_RGBA};
    if (!png_image_write_to_file(&im, capture, 0, flip, 0, NULL))
        die(im.message);
    free(p);
    free(flip);
    fprintf(stderr, "Saved %s\n", capture);
}
static void frame_done(void *data, struct wl_callback *cb, uint32_t time) {
    (void)data;
    (void)time;
    wl_callback_destroy(cb);
    frame_callback = NULL;
    frame_ready = 1;
}
static const struct wl_callback_listener frame_listener = {frame_done};
static void resize(int w, int h) {
    if (w > 0)
        width = w;
    if (h > 0)
        height = h;
    if (viewport)
        wp_viewport_set_destination(viewport, width, height);
    if (egl_window)
        wl_egl_window_resize(egl_window, lround(width * render_scale),
                             lround(height * render_scale), 0, 0);
}
static void layer_configure(void *data, struct zwlr_layer_surface_v1 *s, uint32_t serial,
                            uint32_t w, uint32_t h) {
    (void)data;
    zwlr_layer_surface_v1_ack_configure(s, serial);
    resize(w, h);
    configured = 1;
}
static void layer_closed(void *data, struct zwlr_layer_surface_v1 *s) {
    (void)data;
    (void)s;
    running = 0;
}
static const struct zwlr_layer_surface_v1_listener layer_listener = {layer_configure, layer_closed};
static void wm_ping(void *data, struct xdg_wm_base *s, uint32_t serial) {
    (void)data;
    xdg_wm_base_pong(s, serial);
}
static const struct xdg_wm_base_listener wm_listener = {wm_ping};
static void xdg_configure(void *data, struct xdg_surface *s, uint32_t serial) {
    (void)data;
    xdg_surface_ack_configure(s, serial);
    configured = 1;
}
static const struct xdg_surface_listener xdg_listener = {xdg_configure};
static void top_configure(void *data, struct xdg_toplevel *s, int32_t w, int32_t h,
                          struct wl_array *states) {
    (void)data;
    (void)s;
    (void)states;
    resize(w, h);
}
static void top_close(void *data, struct xdg_toplevel *s) {
    (void)data;
    (void)s;
    running = 0;
}
static const struct xdg_toplevel_listener top_listener = {.configure = top_configure,
                                                          .close = top_close};
static void out_geometry(void *d, struct wl_output *o, int32_t x, int32_t y, int32_t pw, int32_t ph,
                         int32_t sub, const char *make, const char *model, int32_t transform) {
    (void)d;
    (void)o;
    (void)x;
    (void)y;
    (void)pw;
    (void)ph;
    (void)sub;
    (void)make;
    (void)model;
    (void)transform;
}
static void out_mode(void *d, struct wl_output *o, uint32_t f, int32_t w, int32_t h,
                     int32_t refresh) {
    (void)d;
    (void)o;
    (void)f;
    (void)w;
    (void)h;
    (void)refresh;
}
static void out_done(void *d, struct wl_output *o) {
    (void)d;
    (void)o;
}
static void preferred_scale(void *d, struct wp_fractional_scale_v1 *fs, uint32_t scale) {
    (void)d;
    (void)fs;
    if (!scale_override && scale > 0) {
        double next = scale / 120.0;
        if (fabs(next - render_scale) > 1e-4) {
            render_scale = next;
            if (configured)
                resize(width, height);
        }
    }
}
static const struct wp_fractional_scale_v1_listener frac_scale_listener = {preferred_scale};
static void out_scale(void *d, struct wl_output *o, int32_t s) {
    (void)d;
    if (!scale_override && !frac_scale_mgr && output == o && s > 0) {
        render_scale = s;
        if (configured)
            resize(width, height);
    }
}
static void out_name(void *d, struct wl_output *o, const char *name) {
    (void)d;
    if (output_name && strcmp(output_name, name) == 0)
        output = o;
}
static void out_description(void *d, struct wl_output *o, const char *s) {
    (void)d;
    (void)o;
    (void)s;
}
static const struct wl_output_listener out_listener = {out_geometry, out_mode, out_done,
                                                       out_scale,    out_name, out_description};
static void registry_global(void *data, struct wl_registry *r, uint32_t id, const char *interface,
                            uint32_t version) {
    (void)data;
    if (!strcmp(interface, "wp_viewporter"))
        viewporter = wl_registry_bind(r, id, &wp_viewporter_interface, 1);
    else if (!strcmp(interface, "wp_fractional_scale_manager_v1"))
        frac_scale_mgr = wl_registry_bind(r, id, &wp_fractional_scale_manager_v1_interface, 1);
    else if (!strcmp(interface, "wl_compositor"))
        compositor = wl_registry_bind(r, id, &wl_compositor_interface, 4);
    else if (!strcmp(interface, "zwlr_layer_shell_v1"))
        layer_shell = wl_registry_bind(r, id, &zwlr_layer_shell_v1_interface, 1);
    else if (!strcmp(interface, "xdg_wm_base")) {
        wm = wl_registry_bind(r, id, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(wm, &wm_listener, NULL);
    } else if (!strcmp(interface, "wl_output") && output_name && version >= 4) {
        struct wl_output *o = wl_registry_bind(r, id, &wl_output_interface, 4);
        wl_output_add_listener(o, &out_listener, NULL);
    }
}
static void registry_remove(void *d, struct wl_registry *r, uint32_t id) {
    (void)d;
    (void)r;
    (void)id;
}
static const struct wl_registry_listener registry_listener = {registry_global, registry_remove};
int main(int argc, char **argv) {
    pid_t supervisor = getppid();
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0)
        die("Cannot monitor wallpaper supervisor");
    if (getppid() != supervisor)
        return 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--preview"))
            preview = 1;
        else if (!strcmp(argv[i], "--static"))
            static_mode = 1;
        else if (!strcmp(argv[i], "--fps") && i + 1 < argc)
            fps = atof(argv[++i]);
        else if (!strcmp(argv[i], "--scale") && i + 1 < argc) {
            render_scale = atof(argv[++i]);
            scale_override = 1;
        } else if (!strcmp(argv[i], "--period") && i + 1 < argc)
            period = atof(argv[++i]);
        else if (!strcmp(argv[i], "--duration") && i + 1 < argc)
            duration = atof(argv[++i]);
        else if (!strcmp(argv[i], "--epoch") && i + 1 < argc)
            epoch = atof(argv[++i]);
        else if (!strcmp(argv[i], "--capture") && i + 1 < argc)
            capture = argv[++i];
        else if (!strcmp(argv[i], "--output") && i + 1 < argc)
            output_name = argv[++i];
        else if (!strcmp(argv[i], "--assets") && i + 1 < argc)
            snprintf(assets, sizeof assets, "%s", argv[++i]);
        else {
            fprintf(
                stderr,
                "Usage: %s [--preview] [--static] [--fps 30] [--scale 1] [--period 450] [--output "
                "eDP-1] [--assets DIR] [--duration SEC] [--capture FILE.png] [--epoch UNIX]\n",
                argv[0]);
            return strcmp(argv[i], "--help") ? 1 : 0;
        }
    }
    if (!isfinite(fps) || !isfinite(render_scale) || !isfinite(period) || fps < .2 || fps > 60 ||
        render_scale < .25 || render_scale > 3 || period < 60 || duration < 0 ||
        !isfinite(duration) || !isfinite(epoch))
        die("Invalid numeric option");
    if (pipe2(wake_pipe, O_CLOEXEC | O_NONBLOCK))
        die("Cannot create signal pipe");
    struct sigaction sa = {.sa_handler = signal_handler};
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);
    local_tz = g_time_zone_new_local();
    load_cities();
    load_stars();
    starlink_count = starlink_init(starlinks, MAX_STARLINK);
    display = wl_display_connect(NULL);
    if (!display)
        die("Cannot connect to Wayland");
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);
    if (!compositor)
        die("Missing compositor");
    if (output_name && !output)
        die("Requested output not found");
    surface = wl_compositor_create_surface(compositor);
    if (frac_scale_mgr) {
        frac_scale = wp_fractional_scale_manager_v1_get_fractional_scale(frac_scale_mgr, surface);
        wp_fractional_scale_v1_add_listener(frac_scale, &frac_scale_listener, NULL);
    }
    if (preview) {
        if (!wm)
            die("Missing xdg-shell");
        xdg_surface = xdg_wm_base_get_xdg_surface(wm, surface);
        xdg_surface_add_listener(xdg_surface, &xdg_listener, NULL);
        toplevel = xdg_surface_get_toplevel(xdg_surface);
        xdg_toplevel_add_listener(toplevel, &top_listener, NULL);
        xdg_toplevel_set_title(toplevel, "Cities of Earth — native preview");
        xdg_toplevel_set_app_id(toplevel, "cities-earth");
    } else {
        if (!layer_shell)
            die("Missing layer-shell");
        layer = zwlr_layer_shell_v1_get_layer_surface(
            layer_shell, surface, output, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM, "cities-earth");
        zwlr_layer_surface_v1_set_anchor(layer, 15);
        zwlr_layer_surface_v1_set_exclusive_zone(layer, -1);
        zwlr_layer_surface_v1_set_keyboard_interactivity(layer, 0);
        zwlr_layer_surface_v1_add_listener(layer, &layer_listener, NULL);
        struct wl_region *empty = wl_compositor_create_region(compositor);
        wl_surface_set_input_region(surface, empty);
        wl_region_destroy(empty);
    }
    wl_surface_commit(surface);
    while (!configured && running)
        if (wl_display_dispatch(display) < 0)
            die("Configure failed");
    if (!running)
        return 0;
    ed = eglGetDisplay((EGLNativeDisplayType)display);
    if (!eglInitialize(ed, NULL, NULL))
        die("EGL initialization failed");
    eglBindAPI(EGL_OPENGL_ES_API);
    EGLint attrs[] = {EGL_SURFACE_TYPE,
                      EGL_WINDOW_BIT,
                      EGL_RENDERABLE_TYPE,
                      EGL_OPENGL_ES2_BIT,
                      EGL_RED_SIZE,
                      8,
                      EGL_GREEN_SIZE,
                      8,
                      EGL_BLUE_SIZE,
                      8,
                      EGL_ALPHA_SIZE,
                      0,
                      EGL_DEPTH_SIZE,
                      0,
                      EGL_NONE};
    EGLConfig config;
    EGLint count;
    if (!eglChooseConfig(ed, attrs, &config, 1, &count) || !count)
        die("No EGL config");
    EGLint ctx[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    ec = eglCreateContext(ed, config, EGL_NO_CONTEXT, ctx);
    egl_window =
        wl_egl_window_create(surface, lround(width * render_scale), lround(height * render_scale));
    es = eglCreateWindowSurface(ed, config, (EGLNativeWindowType)egl_window, NULL);
    if (!eglMakeCurrent(ed, es, es, ec))
        die("Cannot make EGL current");
    eglSwapInterval(ed, 0);
    if (viewporter) {
        viewport = wp_viewporter_get_viewport(viewporter, surface);
        wp_viewport_set_destination(viewport, width, height);
    } else if (render_scale != 1.0) {
        die("Compositor lacks wp_viewporter");
    }
    struct wl_region *opaque = wl_compositor_create_region(compositor);
    wl_region_add(opaque, 0, 0, INT32_MAX, INT32_MAX);
    wl_surface_set_opaque_region(surface, opaque);
    wl_region_destroy(opaque);
    setup_gl();
    start = monotime();
    double deadline = start;
    int fd = wl_display_get_fd(display);
    while (running) {
        if (wl_display_dispatch_pending(display) < 0)
            break;
        double t = monotime();
        if (duration && t - start >= duration)
            break;
        int is_paused = paused;
        if (is_paused && !was_paused) {
            was_paused = 1;
        } else if (!is_paused && was_paused) {
            was_paused = 0;
            /* Resume from the exact frozen animation timestamp with zero jump,
               and cancel any stale occluded frame callback so we draw right away. */
            prev_frame_mono = t;
            deadline = t;
            if (!frame_ready && frame_callback) {
                wl_callback_destroy(frame_callback);
                frame_callback = NULL;
                frame_ready = 1;
            }
        }
        if (!is_paused && frame_ready && t >= deadline) {
            scene();
            if (capture && duration && t - start + 1 / fps >= duration) {
                screenshot();
                capture = NULL;
            }
            frame_ready = 0;
            frame_callback = wl_surface_frame(surface);
            wl_callback_add_listener(frame_callback, &frame_listener, NULL);
            if (!eglSwapBuffers(ed, es))
                die("EGL swap failed");
            deadline = monotime() + 1 / fps;
            if (static_mode)
                paused = 1;
        }
        while (wl_display_prepare_read(display) != 0)
            if (wl_display_dispatch_pending(display) < 0)
                goto done;
        wl_display_flush(display);
        int timeout = -1;
        t = monotime();
        if (!paused && frame_ready)
            timeout = (int)fmax(0, ceil((deadline - t) * 1000));
        if (duration) {
            int left = fmax(0, ceil((start + duration - t) * 1000));
            if (timeout < 0 || left < timeout)
                timeout = left;
        }
        struct pollfd p[2] = {{fd, POLLIN, 0}, {wake_pipe[0], POLLIN, 0}};
        int result = poll(p, 2, timeout);
        if (result > 0 && (p[1].revents & POLLIN)) {
            char buf[64];
            while (read(wake_pipe[0], buf, sizeof buf) > 0) {
            }
        }
        if (result > 0 && (p[0].revents & POLLIN)) {
            if (wl_display_read_events(display) < 0)
                break;
        } else
            wl_display_cancel_read(display);
        if (result > 0 && (p[0].revents & (POLLERR | POLLHUP)))
            break;
        if (result < 0 && errno != EINTR)
            break;
    }
done:
    if (capture) {
        scene();
        screenshot();
    }
    fprintf(stderr, "Rendered %d frames in %.1fs\n", frame_count, monotime() - start);
    if (frame_callback)
        wl_callback_destroy(frame_callback);
    eglMakeCurrent(ed, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    eglDestroySurface(ed, es);
    eglDestroyContext(ed, ec);
    eglTerminate(ed);
    wl_egl_window_destroy(egl_window);
    if (layer)
        zwlr_layer_surface_v1_destroy(layer);
    if (toplevel)
        xdg_toplevel_destroy(toplevel);
    if (xdg_surface)
        xdg_surface_destroy(xdg_surface);
    if (viewport)
        wp_viewport_destroy(viewport);
    if (frac_scale)
        wp_fractional_scale_v1_destroy(frac_scale);
    if (frac_scale_mgr)
        wp_fractional_scale_manager_v1_destroy(frac_scale_mgr);
    if (local_tz)
        g_time_zone_unref(local_tz);
    wl_surface_destroy(surface);
    wl_display_disconnect(display);
    close(wake_pipe[0]);
    close(wake_pipe[1]);
    return 0;
}
