#pragma once

extern int focom_check_camera;

/* DE camera methods. Keep the original operation order and float stores:
 * the rounded plane distances are used by the second half of the test. */
typedef struct { float x, y, z; } FocomPoint;
typedef struct { FocomPoint normal; float offset; } FocomPlane;

static FocomPoint camera_point(uint32_t address) {
    FocomPoint p;
    memcpy(&p, (const void *)ADDR(address), sizeof p);
    return p;
}

static float camera_float(uint32_t address) {
    float f;
    memcpy(&f, (const void *)ADDR(address), sizeof f);
    return f;
}

static void camera_store(uint32_t address, float value) {
    memcpy((void *)ADDR(address), &value, sizeof value);
}

static double distance_squared(FocomPoint a, FocomPoint b) {
    double x = (double)a.x - b.x;
    double y = (double)a.y - b.y;
    double z = (double)a.z - b.z;
    return (x*x + z*z) + y*y;
}

static double sphere_separation(FocomPoint a, FocomPoint b, double radius) {
    double x = (double)a.x - b.x;
    double y = (double)a.y - b.y;
    double z = (double)a.z - b.z;
    return ((z*z + y*y) + x*x) - radius*radius;
}

static double signed_distance(FocomPlane plane, FocomPoint p) {
    return (((double)plane.normal.z * p.z + (double)plane.normal.y * p.y)
            + (double)plane.normal.x * p.x) + plane.offset;
}

static int camera_classify(uint32_t camera, uint32_t center, uint32_t sp) {
    double radius = camera_float(sp + 16);
    double threshold = camera_float(0x007C35BCu);
    FocomPoint p = camera_point(center);
    if (sphere_separation(camera_point(camera + 0x74), p,
                          radius + camera_float(camera + 0x80)) > threshold)
        return 0;
    if (MEM8(sp + 8) && sphere_separation(camera_point(camera + 0x84), p,
                        radius + camera_float(camera + 0x90)) > threshold)
        return 0;
    /* A NaN payload can depend on which operand the compiler uses as
     * the destination. Defer scratch stores until we know the native
     * path is safe. Fall back before modifying any guest state. */
    if (!isfinite(radius) || center - (sp - 23) < 39 || camera + 0x94 - (sp - 75) < 91)
        return -1;
    const uint32_t slots[4] = {sp + 12, sp - 12, sp - 8, sp - 4};
    float distances[4];
    for (unsigned i = 0; i < 4; ++i) {
        FocomPlane plane;
        memcpy(&plane, (const void *)ADDR(camera + 0x94 + 16*i), sizeof plane);
        double d = signed_distance(plane, p);
        if (!isfinite(d)) return -1;
        distances[i] = (float)d;
        if (d > radius) {
            for (unsigned j = 0; j <= i; ++j) camera_store(slots[j], distances[j]);
            return 0;
        }
    }
    for (unsigned i = 0; i < 4; ++i) camera_store(slots[i], distances[i]);
    float limit = (float)-radius;
    camera_store(sp + 8, limit);
    for (unsigned i = 0; i < 4; ++i)
        if (distances[i] >= limit) return 1;
    return 2;
}

/* The lifted stack is an eight-slot shift register. Even balanced
 * expressions clear the deepest slots touched by their temporary pushes. */
static void camera_drop_tail(unsigned count) {
    memset(g_st + 8 - count, 0, count * sizeof(*g_st));
    memset(g_st_i64 + 8 - count, 0, count * sizeof(*g_st_i64));
}

static void camera_commit_add(uint32_t left, uint32_t right) {
    g_flag_a = left;
    g_flag_b = right;
    g_flag_cf = left + right < left;
    g_flag_k = FK_ADD;
}

static int native_00783F70(void) {
    uint32_t sp = g_esp;
    uint32_t camera = MEM32(g_ecx + 4);
    uint32_t center = MEM32(sp + 12);
    int result = camera_classify(camera, center, sp);
    if (result < 0) return 0;
    g_eax = (uint32_t)result;
    g_ecx = camera;
    g_edx = center;
    g_esp = sp + 20;
    camera_commit_add(sp - 12, 12);
    camera_drop_tail(6);
    return 1;
}

static int native_00784360(void) {
    uint32_t camera = MEM32(g_ecx + 4);
    uint32_t center = MEM32(g_esp + 4);
    double result = distance_squared(camera_point(camera + 0x84), camera_point(center));
    if (!isfinite(result)) return 0;
    g_eax = camera + 0x84;
    g_ecx = center;
    g_esp += 8;
    camera_commit_add(camera, 0x84);
    /* A single result survives four temporary pushes. */
    memmove(g_st + 1, g_st, 4 * sizeof(*g_st));
    memmove(g_st_i64 + 1, g_st_i64, 4 * sizeof(*g_st_i64));
    g_st[0] = result;
    g_st_i64[0] = 0;
    ++g_fp_top;
    camera_drop_tail(3);
    return 1;
}

/* Verification only. The original methods have no outgoing calls. Their
 * only writes are to these registers, flags and five guest stack slots. */
typedef struct {
    uint32_t regs[8], flags[4];
    double stack[8];
    int64_t shadow[8];
    int top;
    unsigned char memory[32];
} CameraState;

static void camera_save(CameraState *s, uint32_t sp) {
    const uint32_t regs[] = {g_eax,g_ebx,g_ecx,g_edx,g_esi,g_edi,g_ebp,g_esp};
    const uint32_t flags[] = {g_flag_k,g_flag_a,g_flag_b,g_flag_cf};
    memcpy(s->regs, regs, sizeof regs);
    memcpy(s->flags, flags, sizeof flags);
    memcpy(s->stack, g_st, sizeof g_st);
    memcpy(s->shadow, g_st_i64, sizeof g_st_i64);
    s->top = g_fp_top;
    memcpy(s->memory, (void *)ADDR(sp - 12), sizeof s->memory);
}

static void camera_compare(uint32_t va, void (*reference)(void), int (*fast)(void)) {
    static unsigned calls[2];
    uint32_t sp = g_esp;
    CameraState before = {0}, after = {0}, expected = {0};
    camera_save(&before, sp);
    if (!fast()) { reference(); return; }
    camera_save(&after, sp);
    g_eax = before.regs[0]; g_ebx = before.regs[1]; g_ecx = before.regs[2]; g_edx = before.regs[3];
    g_esi = before.regs[4]; g_edi = before.regs[5]; g_ebp = before.regs[6]; g_esp = sp;
    g_flag_k = before.flags[0]; g_flag_a = before.flags[1];
    g_flag_b = before.flags[2]; g_flag_cf = before.flags[3];
    memcpy(g_st, before.stack, sizeof g_st);
    memcpy(g_st_i64, before.shadow, sizeof g_st_i64);
    g_fp_top = before.top;
    memcpy((void *)ADDR(sp - 12), before.memory, sizeof before.memory);
    reference();
    camera_save(&expected, sp);
    if (memcmp(&after, &expected, sizeof after)) {
        fprintf(stderr, "[camera-mismatch] va=%08X sp=%08X\n", va, sp);
        abort();
    }
    unsigned count = ++calls[va == 0x00784360u];
    if (!(count & (count - 1)))
        fprintf(stderr, "[camera-verified] va=%08X calls=%u\n", va, count);
}
