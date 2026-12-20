/*
 * musicoterapia_gui.cpp - Binaural + ruído + pesquisa de frequência (FLTK)
 *
 * Modos:
 *   0 - Binaural + ruído rosa (como antes)
 *   1 - Pesquisa de tom: sinusoide pura, ouvido à escolha, 100..14000 Hz
 *   2 - Ruído de banda estreita centrado numa frequência (largura = Q)
 *
 * Tudo é lido em tempo real (blocos de 256 frames + buffer pequeno no aplay),
 * com suavização para não haver cliques.
 *
 * Compilação (Linux):
 *   g++ -O2 -o musicoterapia_gui musicoterapia_gui.cpp -lm -lpthread \
 *       $(fltk-config --cxxflags --ldflags)
 *
 * macOS: o afplay não lê stdin; usa-se o "play" do SoX (brew install sox).
 *
 * Aviso: uso auxiliar. Não substitui avaliação audiológica/médica.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <unistd.h>
#include <pthread.h>
#include <FL/Fl.H>
#include <FL/Fl_Window.H>
#include <FL/Fl_Value_Slider.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Output.H>
#include <FL/Fl_Choice.H>

#define SR        44100
#define PI        3.14159265358979323846
#define BLOCK     256
#define MAX_DUR   3600

typedef struct {
    volatile double freq_esq, freq_dir;   /* modo 0 */
    volatile double freq_busca;           /* modos 1 e 2 */
    volatile double q;                    /* modo 2 */
    volatile double volume, ruido, duracao;
    volatile int    modo;                 /* 0,1,2 */
    volatile int    ouvido;               /* 0 ambos, 1 esq, 2 dir (modos 1,2) */
    volatile int    tocando, parar, erro, fade;
} Estado;

static Estado g = { 200.0, 206.0, 4000.0, 10.0,
                    0.10, 0.08, 600.0,
                    0, 0, 0, 0, 0, 10 };

/* ---------- gerador de números aleatórios rápido ---------- */
static uint32_t rng_state = 12345u;
static inline double white(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return ((double)rng_state / 4294967295.0) * 2.0 - 1.0;
}

/* ---------- ruído rosa ---------- */
typedef struct { double b0,b1,b2,b3,b4,b5,b6; } Pink;
static double pink_next(Pink *s) {
    double w = white();
    s->b0 = 0.99886 * s->b0 + w * 0.0555179;
    s->b1 = 0.99332 * s->b1 + w * 0.0750759;
    s->b2 = 0.96900 * s->b2 + w * 0.1538520;
    s->b3 = 0.86650 * s->b3 + w * 0.3104856;
    s->b4 = 0.55000 * s->b4 + w * 0.5329522;
    s->b5 = -0.7616 * s->b5 - w * 0.0168980;
    double p = s->b0+s->b1+s->b2+s->b3+s->b4+s->b5+s->b6 + w*0.5362;
    s->b6 = w * 0.115926;
    return p * 0.11;
}

/* ---------- biquad passa-banda (RBJ, ganho de pico = 1) ---------- */
typedef struct { double b0, b2, a1, a2, x1, x2, y1, y2, gain; } BP;
static void bp_set(BP *f, double fc, double q) {
    if (fc < 50) fc = 50;
    if (fc > SR * 0.45) fc = SR * 0.45;
    if (q < 1) q = 1;
    double w0 = 2.0 * PI * fc / SR;
    double al = sin(w0) / (2.0 * q);
    double a0 = 1.0 + al;
    f->b0 = al / a0;
    f->b2 = -al / a0;
    f->a1 = -2.0 * cos(w0) / a0;
    f->a2 = (1.0 - al) / a0;
    /* compensa a perda de energia: alvo ~ RMS 0.5 */
    double bw = (PI / 2.0) * fc / q;
    double frac = bw / (SR / 2.0);
    double gn = 0.5 / sqrt((1.0 / 3.0) * (frac > 0.0005 ? frac : 0.0005));
    f->gain = gn > 30.0 ? 30.0 : gn;
}
static inline double bp_run(BP *f, double x) {
    double y = f->b0 * x + f->b2 * f->x2 - f->a1 * f->y1 - f->a2 * f->y2;
    f->x2 = f->x1; f->x1 = x;
    f->y2 = f->y1; f->y1 = y;
    return y * f->gain;
}

static inline int16_t to16(double v) {
    if (v > 1.0) v = 1.0;
    if (v < -1.0) v = -1.0;
    return (int16_t)(v * 32767.0);
}

/* ---------- thread de áudio ---------- */
static void *audio_thread(void *) {
    while (1) {
        if (!g.tocando) { usleep(30000); continue; }
        g.parar = 0;

#if defined(__APPLE__)
        FILE *p = popen("play -q -t raw -r 44100 -e signed -b 16 -c 2 -", "w");
#elif defined(__linux__)
        FILE *p = popen("aplay -q -t raw -f S16_LE -c 2 -r 44100 --buffer-time=60000 -", "w");
#else
        FILE *p = NULL;
#endif
        if (!p) { g.erro = 1; g.tocando = 0; continue; }

        double fe = g.freq_esq, fd = g.freq_dir, fb = g.freq_busca;
        double vol = 0.0, rui = g.ruido;
        double ph_l = 0, ph_r = 0, ph_b = 0;
        Pink pl = {0}, pr = {0};
        BP bp; memset(&bp, 0, sizeof(bp));
        double bp_f = fb, bp_q = g.q;
        bp_set(&bp, bp_f, bp_q);

        int16_t buf[BLOCK * 2];
        uint64_t i = 0;
        int stop_blocks = 0;

        while (stop_blocks < 20) {
            /* parâmetros lidos a cada bloco (tempo real) */
            int modo = g.modo, ouvido = g.ouvido;
            double fe_t = g.freq_esq, fd_t = g.freq_dir, fb_t = g.freq_busca;
            double vol_t = g.volume, rui_t = g.ruido, q_t = g.q;
            double dur = g.duracao;
            int fade = g.fade;

            double total = (modo == 0) ? dur : (double)MAX_DUR;
            if (g.parar || (double)i / SR >= total) { vol_t = 0.0; stop_blocks++; }

            double gl = (modo == 0 || ouvido != 2) ? 1.0 : 0.0;
            double gr = (modo == 0 || ouvido != 1) ? 1.0 : 0.0;

            /* recalcula o filtro só quando muda */
            if (modo == 2 && (fabs(fb - bp_f) > 0.5 || fabs(q_t - bp_q) > 0.01)) {
                bp_f = fb; bp_q = q_t;
                bp_set(&bp, bp_f, bp_q);
            }

            for (int k = 0; k < BLOCK; k++, i++) {
                /* suavização (~10-20 ms) */
                vol += (vol_t - vol) * 0.002;
                rui += (rui_t - rui) * 0.002;
                fe  += (fe_t  - fe)  * 0.0005;
                fd  += (fd_t  - fd)  * 0.0005;
                fb  += (fb_t  - fb)  * 0.0005;

                double sl = 0.0, sr = 0.0;
                if (modo == 0) {
                    ph_l += 2.0 * PI * fe / SR;
                    ph_r += 2.0 * PI * fd / SR;
                    if (ph_l > 2.0 * PI) ph_l -= 2.0 * PI;
                    if (ph_r > 2.0 * PI) ph_r -= 2.0 * PI;
                    sl = sin(ph_l) + rui * pink_next(&pl);
                    sr = sin(ph_r) + rui * pink_next(&pr);

                    double t = (double)i / SR, env = 1.0;
                    if (fade > 0) {
                        if (t < fade) env = t / fade;
                        else if (t > dur - fade) env = (dur - t) / fade;
                        if (env < 0) env = 0;
                    }
                    sl *= env; sr *= env;
                } else if (modo == 1) {
                    ph_b += 2.0 * PI * fb / SR;
                    if (ph_b > 2.0 * PI) ph_b -= 2.0 * PI;
                    double s = sin(ph_b);
                    sl = s * gl; sr = s * gr;
                } else {
                    double s = bp_run(&bp, white());
                    sl = s * gl; sr = s * gr;
                }
                buf[2 * k]     = to16(sl * vol);
                buf[2 * k + 1] = to16(sr * vol);
            }
            if (fwrite(buf, sizeof(int16_t), BLOCK * 2, p) != BLOCK * 2) break;
            fflush(p);
        }

        pclose(p);
        g.tocando = 0;
    }
    return NULL;
}

/* ---------- GUI ---------- */
static Fl_Value_Slider *s_esq, *s_dir, *s_vol, *s_rui, *s_dur, *s_busca, *s_q;
static Fl_Output *o_bat, *o_estado, *o_salvos;
static Fl_Button *b_play;
static Fl_Choice *c_modo, *c_ouvido;
static char salvos[256] = "";

static void atualizar_batimento() {
    char buf[64];
    snprintf(buf, sizeof(buf), "%.1f Hz", fabs(g.freq_dir - g.freq_esq));
    o_bat->value(buf);
}
static void cb_esq(Fl_Widget *, void *)  { g.freq_esq = s_esq->value(); atualizar_batimento(); }
static void cb_dir(Fl_Widget *, void *)  { g.freq_dir = s_dir->value(); atualizar_batimento(); }
static void cb_vol(Fl_Widget *, void *)  { g.volume = s_vol->value(); }
static void cb_rui(Fl_Widget *, void *)  { g.ruido = s_rui->value(); }
static void cb_dur(Fl_Widget *, void *)  { g.duracao = s_dur->value(); }
static void cb_busca(Fl_Widget *, void *){ g.freq_busca = s_busca->value(); }
static void cb_q(Fl_Widget *, void *)    { g.q = s_q->value(); }
static void cb_modo(Fl_Widget *, void *) { g.modo = c_modo->value(); }
static void cb_ouvido(Fl_Widget *, void *){ g.ouvido = c_ouvido->value(); }

static void set_busca(double f) {
    if (f < 100) f = 100;
    if (f > 14000) f = 14000;
    s_busca->value(f);
    g.freq_busca = f;
}
static void cb_step(Fl_Widget *, void *d) { set_busca(s_busca->value() + (long)d); }
static void cb_mul(Fl_Widget *, void *d)  {
    set_busca(s_busca->value() * ((long)d == 1 ? 2.0 : 0.5));
}
static void cb_salvar(Fl_Widget *, void *) {
    char it[32];
    snprintf(it, sizeof(it), "%s%.0f", salvos[0] ? ", " : "", s_busca->value());
    if (strlen(salvos) + strlen(it) < sizeof(salvos) - 8) strcat(salvos, it);
    o_salvos->value(salvos);
}
static void cb_play(Fl_Widget *, void *) {
    if (!g.tocando) {
        g.tocando = 1;
        b_play->label("Parar");
        o_estado->value("A tocar...");
    } else if (!g.parar) {
        g.parar = 1;
        b_play->label("Tocar");
        o_estado->value("Parado");
    }
}
static void tick(void *) {
    if (!g.tocando && strcmp(b_play->label(), "Parar") == 0) {
        b_play->label("Tocar");
        o_estado->value(g.erro ? "Erro: player de áudio indisponível" : "Terminado");
        g.erro = 0;
    }
    Fl::repeat_timeout(0.2, tick, NULL);
}

static Fl_Value_Slider *mk(int x, int y, int w, int h, double lo, double hi,
                           double v, double step, Fl_Callback *cb) {
    Fl_Value_Slider *s = new Fl_Value_Slider(x, y, w, h);
    s->type(FL_HOR_NICE_SLIDER);
    s->bounds(lo, hi);
    s->step(step);
    s->value(v);
    s->callback(cb);
    return s;
}

int main(int argc, char **argv) {
    Fl_Window *win = new Fl_Window(580, 590, "Musicoterapia - Binaural + Pesquisa de frequência");
    int y = 15, h = 26, lx = 15, sx = 190, sw = 375, gap = 8;

    new Fl_Box(lx, y, 170, h, "Modo:");
    c_modo = new Fl_Choice(sx, y, 280, h);
    c_modo->add("Binaural + ruído rosa");
    c_modo->add("Pesquisa de tom (sinusoide)");
    c_modo->add("Ruído de banda estreita");
    c_modo->value(0);
    c_modo->callback(cb_modo);
    y += h + gap;

    new Fl_Box(lx, y, 170, h, "Freq. esquerdo (Hz):");
    s_esq = mk(sx, y, sw, h, 50, 800, g.freq_esq, 0.5, cb_esq);
    y += h + gap;
    new Fl_Box(lx, y, 170, h, "Freq. direito (Hz):");
    s_dir = mk(sx, y, sw, h, 50, 800, g.freq_dir, 0.5, cb_dir);
    y += h + gap;
    new Fl_Box(lx, y, 170, h, "Batimento:");
    o_bat = new Fl_Output(sx, y, 120, h);
    o_bat->value("6.0 Hz");
    y += h + gap;

    new Fl_Box(lx, y, 170, h, "Volume:");
    s_vol = mk(sx, y, sw, h, 0.0, 0.8, g.volume, 0.005, cb_vol);
    y += h + gap;
    new Fl_Box(lx, y, 170, h, "Ruído rosa (modo 0):");
    s_rui = mk(sx, y, sw, h, 0.0, 0.5, g.ruido, 0.005, cb_rui);
    y += h + gap;
    new Fl_Box(lx, y, 170, h, "Duração (s, modo 0):");
    s_dur = mk(sx, y, sw, h, 30, 1800, g.duracao, 1, cb_dur);
    y += h + 16;

    /* ---- Pesquisa de frequência ---- */
    new Fl_Box(lx, y, 540, h, "Pesquisa de frequência (modos 1 e 2)");
    y += h + gap;
    new Fl_Box(lx, y, 170, h, "Ouvido:");
    c_ouvido = new Fl_Choice(sx, y, 150, h);
    c_ouvido->add("Ambos");
    c_ouvido->add("Esquerdo");
    c_ouvido->add("Direito");
    c_ouvido->value(0);
    c_ouvido->callback(cb_ouvido);
    y += h + gap;

    new Fl_Box(lx, y, 170, h, "Frequência (Hz):");
    s_busca = mk(sx, y, sw, h, 100, 14000, g.freq_busca, 1, cb_busca);
    y += h + gap;

    int bx = sx, bw = 58;
    Fl_Button *b;
    b = new Fl_Button(bx, y, bw, h, "-100"); b->callback(cb_step, (void *)(long)-100); bx += bw + 4;
    b = new Fl_Button(bx, y, bw, h, "-10");  b->callback(cb_step, (void *)(long)-10);  bx += bw + 4;
    b = new Fl_Button(bx, y, bw, h, "+10");  b->callback(cb_step, (void *)(long)10);   bx += bw + 4;
    b = new Fl_Button(bx, y, bw, h, "+100"); b->callback(cb_step, (void *)(long)100);  bx += bw + 12;
    b = new Fl_Button(bx, y, 50, h, "÷2");   b->callback(cb_mul, (void *)(long)0);     bx += 54;
    b = new Fl_Button(bx, y, 50, h, "×2");   b->callback(cb_mul, (void *)(long)1);
    y += h + gap;

    new Fl_Box(lx, y, 170, h, "Largura Q (modo 2):");
    s_q = mk(sx, y, sw, h, 1, 40, g.q, 0.5, cb_q);
    y += h + gap;

    b = new Fl_Button(lx, y, 160, h, "Anotar frequência");
    b->callback(cb_salvar);
    o_salvos = new Fl_Output(sx, y, sw, h);
    y += h + 16;

    b_play = new Fl_Button(lx, y, 120, 34, "Tocar");
    b_play->callback(cb_play);
    o_estado = new Fl_Output(lx + 140, y, 260, 34);
    o_estado->value("Parado");
    y += 44;

    new Fl_Box(lx, y, 550, 50,
        "Use fones estéreo. Comece com volume baixo e suba devagar.\n"
        "Uso auxiliar; não substitui avaliação médica/audiológica.");

    win->end();
    win->show(argc, argv);

    pthread_t th;
    pthread_create(&th, NULL, audio_thread, NULL);
    Fl::add_timeout(0.2, tick, NULL);
    return Fl::run();
}