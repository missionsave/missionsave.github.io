/* joints.c - cadeia de servos + rampa sincronizada + FK 3x4 + TCP p/ OCCT 8
 * PC:  gcc -std=gnu11 -O2 -DTEST_MAIN [-DSEND_OCCT] joints.c -lm -pthread
 * MCU: -DUSE_FREERTOS
 *
 * Pacotes (little-endian, packed):
 *   0x55 SYNC_ANGULOS  MCU -> servos   (ângulos)
 *   0x56 SYNC_EIXOS    MCU -> servos   (eixos)
 *   0x57 SYNC_TRS      servos -> OCCT  (matrizes, a cada tick)
 *   0x58 SYNC_NOMES    servos -> OCCT  (peças de cada servo, 1x após connect)
 *
 * Cada servo tem até MAX_PARTS peças "coladas": todas seguem a mesma matriz.
 * A matriz publicada do servo i é acumulada (M_0·...·R_i), por isso as peças
 * dos servos seguintes acompanham os anteriores. A cadeia tem de estar
 * ordenada pai -> filho.
 */
#include <math.h>
#include <time.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
#include <stdio.h>

#ifdef SEND_OCCT
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <errno.h>
#define SEND_FLAGS MSG_NOSIGNAL
#endif

#ifdef USE_FREERTOS
#include "FreeRTOS.h"
#include "task.h"
#define LOCK()   taskENTER_CRITICAL()
#define UNLOCK() taskEXIT_CRITICAL()
#else
#define LOCK()
#define UNLOCK()
#endif

#define PI180            0.017453292519943295f
#define MAX_SERVOS       8
#define PART_LEN         16
#define MAX_PARTS        4
#define STEP_TENTHS_MAX  18
#define TICK_MS          10
#define HDR_BYTE         0xAAu
#define SYNC_ANGULOS     0x55u
#define SYNC_EIXOS       0x56u
#define SYNC_TRS         0x57u
#define SYNC_NOMES       0x58u

/* ------------------------------------------------------------------ */
/* vec3 + trsf (3x4 row-major, bottom row implícita 0 0 0 1)          */
/* ------------------------------------------------------------------ */
typedef struct { float x, y, z; } vec3;
typedef struct { float m[12]; } trsf;

static void trsf_id(trsf *T) {
    memset(T, 0, sizeof(*T));
    T->m[0] = T->m[5] = T->m[10] = 1.0f;
}

/* Rotação por 'deg' em torno de 'axis' (não unit.) passando por 'p' */
static void trsf_rot(trsf *T, vec3 axis, float deg, vec3 p) {
    float d = axis.x*axis.x + axis.y*axis.y + axis.z*axis.z;
    if (d < 1e-12f || deg == 0.0f) { trsf_id(T); return; }
    float inv = 1.0f / sqrtf(d);
    float x = axis.x*inv, y = axis.y*inv, z = axis.z*inv;
    float a = deg * PI180, c = cosf(a), s = sinf(a), q = 1.0f - c;

    float r00=c+x*x*q,   r01=x*y*q-z*s, r02=x*z*q+y*s;
    float r10=y*x*q+z*s, r11=c+y*y*q,   r12=y*z*q-x*s;
    float r20=z*x*q-y*s, r21=z*y*q+x*s, r22=c+z*z*q;

    float tx = p.x - (r00*p.x + r01*p.y + r02*p.z);
    float ty = p.y - (r10*p.x + r11*p.y + r12*p.z);
    float tz = p.z - (r20*p.x + r21*p.y + r22*p.z);

    T->m[0]=r00; T->m[1]=r01; T->m[2]=r02;  T->m[3]=tx;
    T->m[4]=r10; T->m[5]=r11; T->m[6]=r12;  T->m[7]=ty;
    T->m[8]=r20; T->m[9]=r21; T->m[10]=r22; T->m[11]=tz;
}

static void trsf_mul(trsf *C, const trsf *A, const trsf *B) { /* C = A·B */
    trsf t;
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++)
            t.m[i*4+j] = A->m[i*4+0]*B->m[j]
                       + A->m[i*4+1]*B->m[4+j]
                       + A->m[i*4+2]*B->m[8+j];
        t.m[i*4+3] = A->m[i*4+0]*B->m[3]
                   + A->m[i*4+1]*B->m[7]
                   + A->m[i*4+2]*B->m[11]
                   + A->m[i*4+3];
    }
    *C = t;
}

/* ------------------------------------------------------------------ */
/* Servo                                                              */
/* ------------------------------------------------------------------ */
typedef enum { SERVO_OFF = 0, SERVO_MOVE, SERVO_HOLD } servo_mode_t;

typedef struct {
    int          index;
    float        anglemin, anglemax;
    float        angle_home;     /* pose de repouso — coincide com a geometria */
    float        angle;          /* posição atual em graus */
    int          rotatedir;      /* +1 ou -1 */
    vec3         rest_axisbegin; /* fixo, frame de repouso */
    vec3         rest_axis;      /* fixo, frame de repouso */
    servo_mode_t mode;
    int16_t      cur_tenths, tgt_tenths, step_tenths;
    uint8_t      part_count;     /* preenchido em servos_init */
    char         parts[MAX_PARTS][PART_LEN]; /* 16 bytes fixos; NUL só se couber */
} osgdr;
// static const osgdr cfg[] = {
// 	{ .angle = 0.0f, .anglemin = -180.0f, .anglemax = 180.0f,
// 	  .rotatedir = 1,
// 	  .rest_axisbegin = { 1800, 1600, -250 },
// 	  .rest_axis      = { 0, 0, 1 },
// 	  .parts          = { "base2", "base_anexed_part" } },
// 	{ .angle = 0.0f, .anglemin = -90.0f, .anglemax = 90.0f,
// 	  .rotatedir = 1,
// 	  .rest_axisbegin = { 840, 1200, -460 },
// 	  .rest_axis      = { 1, 0, 0 },
// 	  .parts          = { "ptest" } }
// };
// uint8_t MAX_SERVOS;
// __attribute__((constructor))
// static void servos_init(void) {
//     /* corre automaticamente antes do main() */
// 	MAX_SERVOS=(uint8_t)(sizeof(cfg) / sizeof(cfg[0])
// }

static osgdr servos[MAX_SERVOS];
static int   servo_count = 0;

/* Última matriz publicada por servo (índice = servo) */
static trsf     g_last_trsf[MAX_SERVOS];
static int      g_last_count = 0;
static uint32_t g_seq = 0;

static void compute_fk(void) {
    trsf M; trsf_id(&M);
    for (int i = 0; i < servo_count; i++) {
        osgdr *s = &servos[i];
        float d = (s->angle - s->angle_home) * (float)s->rotatedir;
        while (d >  180.0f) d -= 360.0f;
        while (d < -180.0f) d += 360.0f;
        trsf R; trsf_rot(&R, s->rest_axis, d, s->rest_axisbegin);
        trsf_mul(&M, &M, &R);
        g_last_trsf[i] = M;
    }
    g_last_count = servo_count;
    g_seq++;
}

/* ------------------------------------------------------------------ */
/* Socket → OCCT 8 (opcional)                                         */
/* ------------------------------------------------------------------ */
#ifdef SEND_OCCT
#pragma pack(push, 1)
typedef struct {
    uint8_t  header;                 /* 0xAA */
    uint8_t  tipo;                   /* 0x57 */
    uint32_t seq;
    uint8_t  count;
    float    trsf[MAX_SERVOS][12];
} PacoteTRS;

typedef struct {
    uint8_t  nparts;
    char     part[MAX_PARTS][PART_LEN];
} ServoNomes;

typedef struct {
    uint8_t    header;               /* 0xAA */
    uint8_t    tipo;                 /* 0x58 */
    uint8_t    count;                /* nº de servos */
    ServoNomes s[MAX_SERVOS];
} PacoteNomes;
#pragma pack(pop)

static int g_sock = -1;

static void sock_send(const void *p, size_t n) {
    if (g_sock < 0) return;
    const uint8_t *b = p;
    while (n) {
        ssize_t w = send(g_sock, b, n, SEND_FLAGS);
        if (w <= 0) { close(g_sock); g_sock = -1; return; }
        b += w; n -= (size_t)w;
    }
}

void occt_publish_names(void) {
    if (g_sock < 0 || servo_count <= 0) return;
    PacoteNomes pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.header = HDR_BYTE;
    pkt.tipo   = SYNC_NOMES;
    pkt.count  = (uint8_t)servo_count;
    for (int i = 0; i < servo_count; i++) {
        pkt.s[i].nparts = servos[i].part_count;
        memcpy(pkt.s[i].part, servos[i].parts, sizeof(servos[i].parts));
    }
    sock_send(&pkt, sizeof(pkt));
}

int occt_connect(const char *host, int port) {
    if (g_sock >= 0) { close(g_sock); g_sock = -1; }
    g_sock = socket(AF_INET, SOCK_STREAM, 0);
    if (g_sock < 0) return -1;
    int one = 1;
    setsockopt(g_sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_port   = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        close(g_sock); g_sock = -1; return -2;
    }
    if (connect(g_sock, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
        close(g_sock); g_sock = -1; return -3;
    }
    occt_publish_names();
    return 0;
}

void occt_disconnect(void) {
    if (g_sock >= 0) { close(g_sock); g_sock = -1; }
}

void occt_publish(void) {
    if (g_sock < 0 || g_last_count <= 0) return;
    PacoteTRS pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.header = HDR_BYTE;
    pkt.tipo   = SYNC_TRS;
    pkt.seq    = g_seq;
    pkt.count  = (uint8_t)g_last_count;
    for (int i = 0; i < g_last_count; i++)
        memcpy(pkt.trsf[i], g_last_trsf[i].m, 12*sizeof(float));
    sock_send(&pkt, sizeof(pkt));
}
#else
int  occt_connect(const char *h, int p) { (void)h; (void)p; return -1; }
void occt_disconnect(void) {}
void occt_publish_names(void) {}
void occt_publish(void) {}
#endif

/* ------------------------------------------------------------------ */
/* Hardware                                                           */
/* ------------------------------------------------------------------ */
static void hw_write(int idx, int16_t tenths) { (void)idx; (void)tenths; }
static void hw_off  (int idx)                  { (void)idx; }

/* ------------------------------------------------------------------ */
/* Setup + rampa + sincronização                                      */
/* ------------------------------------------------------------------ */
static void init_one(int idx) {
    osgdr *s = &servos[idx];
    s->index = idx;
    s->part_count = 0;
    while (s->part_count < MAX_PARTS && s->parts[s->part_count][0])
        s->part_count++;
    s->angle_home = s->angle;
    s->cur_tenths = (int16_t)lroundf(s->angle * 10.0f);
    s->tgt_tenths = s->cur_tenths;
    if (s->step_tenths == 0) s->step_tenths = STEP_TENTHS_MAX;
    s->mode = SERVO_HOLD;
}

void servos_init(const osgdr *cfg, int count) {
    servo_count = 0;
    int n = count < MAX_SERVOS ? count : MAX_SERVOS;
    for (int i = 0; i < n; i++) {
        servos[i] = cfg[i];
        init_one(i);
        servo_count++;
    }
    compute_fk();
}

void servos_setup(void) {
    servo_count = 0;
    for (int i = 0; i < MAX_SERVOS; i++) {
        init_one(i);
        servo_count++;
    }
    compute_fk();
}

void osgdr_set_axis_from_mcu(int idx, vec3 axisbegin, vec3 axis) {
    if (idx < 0 || idx >= servo_count) return;
    float d = axis.x*axis.x + axis.y*axis.y + axis.z*axis.z;
    if (d < 1e-12f) return;
    float inv = 1.0f / sqrtf(d);
    LOCK();
    servos[idx].rest_axisbegin = axisbegin;
    servos[idx].rest_axis      = (vec3){ axis.x*inv, axis.y*inv, axis.z*inv };
    UNLOCK();
    compute_fk();
    occt_publish();
}

void osgdr_set_target(osgdr *s, float target_deg, float step_deg_per_tick) {
    if (target_deg < s->anglemin) target_deg = s->anglemin;
    if (target_deg > s->anglemax) target_deg = s->anglemax;
    int16_t st = (int16_t)lroundf(step_deg_per_tick * 10.0f);
    if (st < 1) st = 1;
    if (st > STEP_TENTHS_MAX) st = STEP_TENTHS_MAX;
    LOCK();
    s->cur_tenths  = (int16_t)lroundf(s->angle * 10.0f);
    s->tgt_tenths  = (int16_t)lroundf(target_deg * 10.0f);
    s->step_tenths = st;
    s->mode        = (s->cur_tenths == s->tgt_tenths) ? SERVO_HOLD : SERVO_MOVE;
    UNLOCK();
}

void osgdr_hold(osgdr *s) {
    LOCK();
    s->tgt_tenths = s->cur_tenths = (int16_t)lroundf(s->angle * 10.0f);
    s->step_tenths = 0; s->mode = SERVO_HOLD;
    UNLOCK();
}

void osgdr_off(osgdr *s) {
    LOCK(); s->mode = SERVO_OFF; s->step_tenths = 0; UNLOCK();
    hw_off(s->index);
}

int servos_busy(void) {
    for (int i = 0; i < servo_count; i++)
        if (servos[i].mode == SERVO_MOVE) return 1;
    return 0;
}

/* targets_deg[i] < 0 → desliga */
void servos_move_sync(const float *targets_deg, int count,
                      uint32_t duration_ms, uint32_t tick_ms) {
    if (!targets_deg || count <= 0) return;
    if (tick_ms == 0) tick_ms = TICK_MS;
    uint32_t total_ticks = duration_ms / tick_ms;
    if (!total_ticks) total_ticks = 1;

    int n = count < servo_count ? count : servo_count;
    int16_t dist[MAX_SERVOS] = {0};
    uint8_t is_off[MAX_SERVOS] = {0};
    uint32_t max_ticks = total_ticks;

    LOCK();
    for (int i = 0; i < n; i++) {
        osgdr *s = &servos[i];
        if (targets_deg[i] < 0.0f) {
            is_off[i] = 1; s->mode = SERVO_OFF; s->step_tenths = 0; continue;
        }
        float deg = targets_deg[i];
        if (deg < s->anglemin) deg = s->anglemin;
        if (deg > s->anglemax) deg = s->anglemax;
        s->cur_tenths = (int16_t)lroundf(s->angle * 10.0f);
        s->tgt_tenths = (int16_t)lroundf(deg * 10.0f);
        int16_t d = (int16_t)(s->tgt_tenths - s->cur_tenths);
        if (d < 0) d = (int16_t)-d;
        dist[i] = d;
        uint32_t mt = ((uint32_t)d + STEP_TENTHS_MAX - 1) / STEP_TENTHS_MAX;
        if (mt > max_ticks) max_ticks = mt;
    }
    for (int i = 0; i < n; i++) {
        osgdr *s = &servos[i];
        if (is_off[i]) continue;
        if (dist[i] == 0) { s->step_tenths = 0; s->mode = SERVO_HOLD; }
        else {
            int32_t st = ((int32_t)dist[i] + (int32_t)max_ticks - 1) / (int32_t)max_ticks;
            if (st < 1) st = 1;
            if (st > STEP_TENTHS_MAX) st = STEP_TENTHS_MAX;
            s->step_tenths = (int16_t)st;
            s->mode        = SERVO_MOVE;
        }
    }
    UNLOCK();
    for (int i = 0; i < n; i++) if (is_off[i]) hw_off(servos[i].index);
}

void servos_tick(void) {
    int changed = 0;
    for (int i = 0; i < servo_count; i++) {
        osgdr *s = &servos[i];
        int16_t delta = 0;
        LOCK();
        if (s->mode == SERVO_MOVE) {
            int16_t diff = (int16_t)(s->tgt_tenths - s->cur_tenths);
            if      (diff >  s->step_tenths) delta =  s->step_tenths;
            else if (diff < -s->step_tenths) delta = -s->step_tenths;
            else { delta = diff; s->mode = SERVO_HOLD; }
            s->cur_tenths = (int16_t)(s->cur_tenths + delta);
            s->angle      = (float)s->cur_tenths * 0.1f;
        }
        UNLOCK();
        if (delta) { changed = 1; hw_write(s->index, s->cur_tenths); }
    }
    if (changed) { compute_fk(); occt_publish(); }
}

/* ------------------------------------------------------------------ */
/* Parser MCU (0x55 / 0x56)                                           */
/* ------------------------------------------------------------------ */
#pragma pack(push, 1)
typedef struct {
    uint8_t  header, tipo;
    uint32_t seq;
    int16_t  ang_q15[MAX_SERVOS];
} PacoteAngulos;

typedef struct {
    uint8_t header, tipo, idx;
    float   axisbegin[3];
    float   axis[3];
} PacoteEixo;
#pragma pack(pop)

void servos_process_mcu_bytes(const uint8_t *dados, size_t len,
                                uint32_t duration_ms, uint32_t tick_ms) {
    static int estado = 0, esperado = 0;
    static uint8_t buf[sizeof(PacoteAngulos)];
    static size_t pos = 0;

    for (size_t i = 0; i < len; i++) {
        uint8_t b = dados[i];
        if (estado == 0) {
            if (b == HDR_BYTE) { buf[0] = b; pos = 1; estado = 1; }
        } else if (estado == 1) {
            if (b == SYNC_ANGULOS)    { buf[1]=b; pos=2; esperado=sizeof(PacoteAngulos); estado=2; }
            else if (b == SYNC_EIXOS) { buf[1]=b; pos=2; esperado=sizeof(PacoteEixo);    estado=2; }
            else if (b == HDR_BYTE)   { buf[0]=b; pos=1; }
            else                      { pos=0; estado=0; }
        } else {
            buf[pos++] = b;
            if ((int)pos == esperado) {
                if (buf[1] == SYNC_ANGULOS) {
                    const PacoteAngulos *p = (const PacoteAngulos*)buf;
                    float tg[MAX_SERVOS];
                    int n = servo_count < MAX_SERVOS ? servo_count : MAX_SERVOS;
                    for (int k = 0; k < n; k++)
                        tg[k] = ((float)p->ang_q15[k] / 10000.0f) / PI180;
                    servos_move_sync(tg, n, duration_ms, tick_ms);
                } else {
                    const PacoteEixo *p = (const PacoteEixo*)buf;
                    vec3 ab = { p->axisbegin[0], p->axisbegin[1], p->axisbegin[2] };
                    vec3 ax = { p->axis[0], p->axis[1], p->axis[2] };
                    osgdr_set_axis_from_mcu(p->idx, ab, ax);
                }
                pos = 0; esperado = 0; estado = 0;
            }
        }
    }
}

#ifdef USE_FREERTOS
static TaskHandle_t s_task;
static void servos_task(void *pv) {
    (void)pv;
    for (;;) {
        if (servos_busy()) { servos_tick(); vTaskDelay(pdMS_TO_TICKS(TICK_MS)); }
        else               ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    }
}
void servos_start(void) {
    xTaskCreate(servos_task, "Servos", configMINIMAL_STACK_SIZE + 256,
                NULL, tskIDLE_PRIORITY + 2, &s_task);
}
void servos_wake(void) { xTaskNotifyGive(s_task); }
#endif

/* ------------------------------------------------------------------ */
/* Teste PC                                                           */
/* ------------------------------------------------------------------ */
#ifdef TEST_MAIN
#define SERVO_COUNT() ((int)(sizeof(servos) / sizeof(servos[0])))

typedef const float angles[];
static void motion(angles pose, uint32_t duration_ms) {
    servos_move_sync(pose, servo_count, duration_ms, TICK_MS);
    int ticks = 0;
    while (servos_busy()) {
        servos_tick();
        ticks++;
        nanosleep(&(struct timespec){0, TICK_MS * 1000000L}, NULL);
    }
    printf("== final ticks=%d  s0=%.1f  s1=%.1f\n",
           ticks, servos[0].angle, servo_count > 1 ? servos[1].angle : 0.0f);
}
// region global_scope, functions allowed
const osgdr cfg[] = {
	{ .angle = 0.0f, .anglemin = -180.0f, .anglemax = 180.0f,
	  .rotatedir = 1,
	  .rest_axisbegin = { 1800, 1600, -250 },
	  .rest_axis      = { 0, 0, 1 },
	  .parts          = { "base2", "base_anexed_part" } },
	{ .angle = 0.0f, .anglemin = -90.0f, .anglemax = 90.0f,
	  .rotatedir = 1,
	  .rest_axisbegin = { 840, 1200, -460 },
	  .rest_axis      = { 1, 0, 0 },
	  .parts          = { "ptest" } }
};
//global_scope_end
int main(void) {
    servos_init(cfg, (int)(sizeof(cfg) / sizeof(cfg[0])));

#ifdef SEND_OCCT
    if (occt_connect("127.0.0.1", 5555) == 0) {
        printf("TCP OK -> 127.0.0.1:5555\n");
        occt_publish();
    } else {
        printf("aviso: sem OCCT — modo local\n");
    }
#endif


	// region main_scope flow, no functions allowed
    for (;;) {
        printf("servos=%d\n", servo_count);
        motion((angles){ 180, 90 }, 40000);
        motion((angles){ -1, 45 },  40000);
        motion((angles){ 10, 90 },  2000);
        motion((angles){ 90, -1 },  20000);
    }
	
	//main_scope_end
#ifdef SEND_OCCT
    occt_disconnect();
#endif
    return 0;
}
#endif
