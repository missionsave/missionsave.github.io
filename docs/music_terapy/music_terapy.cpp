/*
 * musicoterapia_gui_v2.cpp - Sessão combinada + pesquisa de frequência (FLTK)
 *
 * Modos:
 *   0 - SESSÃO COMPLETA: binaural + ruído rosa + mascaramento (ruído de banda
 *       estreita centrado na frequência encontrada), cada camada com o seu nível
 *   1 - Pesquisa de tom: sinusoide pura 100..14000 Hz (ouvido à escolha)
 *   2 - Pesquisa por ruído de banda estreita (largura = Q)
 *
 * Fluxo sugerido:
 *   1) Modo 1: encontra o tom mais parecido (usa ÷2 / ×2 para evitar erro de oitava)
 *   2) Modo 2: confirma com ruído de banda estreita e ajusta Q
 *   3) Modo 0: a frequência/Q/ouvido escolhidos passam a ser o mascaramento,
 *      combinado com o binaural e o ruído rosa
 *
 * Tudo é lido em tempo real (blocos de 256 frames, buffer de 60 ms no aplay).
 * Config guardada em ~/.musicoterapia.cfg
 *
 * Compilação (Linux):
 *   g++ -O2 -o musicoterapia_gui2 musicoterapia_gui_v2.cpp -lm -lpthread $(fltk-config --cxxflags --ldflags)
 * macOS: usa o "play" do SoX (brew install sox), porque o afplay não lê stdin.
 *
 * Aviso: uso auxiliar. Não substitui avaliação audiológica/médica.
 */
 #ifdef __EMSCRIPTEN__
 #include <emscripten.h>
 
 // Declara a função JS que vai receber o buffer
 EM_JS(void, js_tocar_buffer, (const float* data, int n_frames), {
     // Copia para um Float32Array do heap e chama window.tocarBuffer
     const interleaved = HEAPF32.subarray(data >> 2, (data >> 2) + n_frames * 2);
     const copia = new Float32Array(interleaved); // cópia, porque o heap pode mudar
     window.tocarBuffer(copia, n_frames / 44100);
 });
 
 EM_JS(void, js_parar_audio, (void), {
     window.pararAudio();
 });
 
 EM_JS(void, js_init_audio, (void), {
     window.initAudio();
 });
 #endif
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
    volatile double freq_esq, freq_dir;   /* binaural (modo 0) */
    volatile double freq_busca;           /* centro do mascaramento / pesquisa */
    volatile double q;                    /* largura do mascaramento */
    volatile double volume;               /* master */
    volatile double bin;                  /* nível binaural (modo 0) */
    volatile double ruido;                /* nível ruído rosa (modo 0) */
    volatile double mask;                 /* nível mascaramento (modo 0) */
    volatile double duracao;              /* s (modo 0) */
    volatile double decorrido;            /* s */
    volatile int    modo, ouvido;         /* ouvido: 0 ambos, 1 esq, 2 dir */
    volatile int    tocando, parar, erro, fade;
} Estado;

static Estado g = { 200.0, 206.0, 4000.0, 10.0,
                    0.10, 1.0, 0.08, 0.50, 600.0, 0.0,
                    0, 0, 0, 0, 0, 10 };

/* ---------- aleatório rápido ---------- */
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

/* ---------- biquad passa-banda (RBJ) ---------- */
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
        g.decorrido = 0;

#ifdef __EMSCRIPTEN__
        /* ---------- WASM: gera bloco a bloco e envia para o JS ---------- */
        js_init_audio();

        double fe = g.freq_esq, fd = g.freq_dir, fb = g.freq_busca;
        double vol = 0.0, bin = g.bin, rui = g.ruido, msk = g.mask;
        double ph_l = 0, ph_r = 0, ph_b = 0;
        Pink pl = {0}, pr = {0};
        BP bp; memset(&bp, 0, sizeof(bp));
        double bp_f = fb, bp_q = g.q;
        bp_set(&bp, bp_f, bp_q);

        /* buffer estéreo em float para enviar ao JS (intercalado L,R) */
        float *fbuf = (float*)malloc((size_t)BLOCK * 2 * sizeof(float));
        if (!fbuf) { g.erro = 1; g.tocando = 0; continue; }

        uint64_t i = 0;
        int stop_blocks = 0;

        while (stop_blocks < 20) {
            int modo = g.modo, ouvido = g.ouvido, fade = g.fade;
            double fe_t = g.freq_esq, fd_t = g.freq_dir, fb_t = g.freq_busca;
            double vol_t = g.volume, bin_t = g.bin, rui_t = g.ruido, msk_t = g.mask;
            double q_t = g.q, dur = g.duracao;

            double total = (modo == 0) ? dur : (double)MAX_DUR;
            if (g.parar || (double)i / SR >= total) { vol_t = 0.0; stop_blocks++; }

            double gl = (ouvido != 2) ? 1.0 : 0.0;
            double gr = (ouvido != 1) ? 1.0 : 0.0;

            if (modo != 1 && (fabs(fb - bp_f) > 0.5 || fabs(q_t - bp_q) > 0.01)) {
                bp_f = fb; bp_q = q_t;
                bp_set(&bp, bp_f, bp_q);
            }

            for (int k = 0; k < BLOCK; k++, i++) {
                vol += (vol_t - vol) * 0.002;
                bin += (bin_t - bin) * 0.002;
                rui += (rui_t - rui) * 0.002;
                msk += (msk_t - msk) * 0.002;
                fe  += (fe_t  - fe)  * 0.0005;
                fd  += (fd_t  - fd)  * 0.0005;
                fb  += (fb_t  - fb)  * 0.0005;

                double sl = 0.0, sr = 0.0;
                if (modo == 0) {
                    ph_l += 2.0 * PI * fe / SR;
                    ph_r += 2.0 * PI * fd / SR;
                    if (ph_l > 2.0 * PI) ph_l -= 2.0 * PI;
                    if (ph_r > 2.0 * PI) ph_r -= 2.0 * PI;

                    double m = bp_run(&bp, white()) * msk;
                    sl = bin * sin(ph_l) + rui * pink_next(&pl) + m * gl;
                    sr = bin * sin(ph_r) + rui * pink_next(&pr) + m * gr;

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

                fbuf[2 * k]     = (float)(sl * vol);
                fbuf[2 * k + 1] = (float)(sr * vol);
            }

            g.decorrido = (double)i / SR;

            /* Envia o bloco ao JS. Se a fila estiver cheia, o JS devolve 0
               e esperamos um pouco para não estourar a memória. */
            if (!js_enviar_bloco(fbuf, BLOCK)) {
                usleep(5000); /* 5 ms de backpressure */
            }
        }

        free(fbuf);
        js_parar_audio();
        g.tocando = 0;

#else
        /* ---------- DESKTOP: popen para aplay/play ---------- */
#if defined(__APPLE__)
        FILE *p = popen("play -q -t raw -r 44100 -e signed -b 16 -c 2 -", "w");
#elif defined(__linux__)
        FILE *p = popen("aplay -q -t raw -f S16_LE -c 2 -r 44100 --buffer-time=60000 -", "w");
#else
        FILE *p = NULL;
#endif
        if (!p) { g.erro = 1; g.tocando = 0; continue; }

        double fe = g.freq_esq, fd = g.freq_dir, fb = g.freq_busca;
        double vol = 0.0, bin = g.bin, rui = g.ruido, msk = g.mask;
        double ph_l = 0, ph_r = 0, ph_b = 0;
        Pink pl = {0}, pr = {0};
        BP bp; memset(&bp, 0, sizeof(bp));
        double bp_f = fb, bp_q = g.q;
        bp_set(&bp, bp_f, bp_q);

        int16_t buf[BLOCK * 2];
        uint64_t i = 0;
        int stop_blocks = 0;

        while (stop_blocks < 20) {
            int modo = g.modo, ouvido = g.ouvido, fade = g.fade;
            double fe_t = g.freq_esq, fd_t = g.freq_dir, fb_t = g.freq_busca;
            double vol_t = g.volume, bin_t = g.bin, rui_t = g.ruido, msk_t = g.mask;
            double q_t = g.q, dur = g.duracao;

            double total = (modo == 0) ? dur : (double)MAX_DUR;
            if (g.parar || (double)i / SR >= total) { vol_t = 0.0; stop_blocks++; }

            double gl = (ouvido != 2) ? 1.0 : 0.0;
            double gr = (ouvido != 1) ? 1.0 : 0.0;

            if (modo != 1 && (fabs(fb - bp_f) > 0.5 || fabs(q_t - bp_q) > 0.01)) {
                bp_f = fb; bp_q = q_t;
                bp_set(&bp, bp_f, bp_q);
            }

            for (int k = 0; k < BLOCK; k++, i++) {
                vol += (vol_t - vol) * 0.002;
                bin += (bin_t - bin) * 0.002;
                rui += (rui_t - rui) * 0.002;
                msk += (msk_t - msk) * 0.002;
                fe  += (fe_t  - fe)  * 0.0005;
                fd  += (fd_t  - fd)  * 0.0005;
                fb  += (fb_t  - fb)  * 0.0005;

                double sl = 0.0, sr = 0.0;
                if (modo == 0) {
                    ph_l += 2.0 * PI * fe / SR;
                    ph_r += 2.0 * PI * fd / SR;
                    if (ph_l > 2.0 * PI) ph_l -= 2.0 * PI;
                    if (ph_r > 2.0 * PI) ph_r -= 2.0 * PI;

                    double m = bp_run(&bp, white()) * msk;
                    sl = bin * sin(ph_l) + rui * pink_next(&pl) + m * gl;
                    sr = bin * sin(ph_r) + rui * pink_next(&pr) + m * gr;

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
            g.decorrido = (double)i / SR;
            if (fwrite(buf, sizeof(int16_t), BLOCK * 2, p) != BLOCK * 2) break;
            fflush(p);
        }

        pclose(p);
        g.tocando = 0;
#endif
    }
    return NULL;
}

/* ---------- GUI ---------- */
static Fl_Value_Slider *s_esq, *s_dir, *s_vol, *s_bin, *s_rui, *s_msk, *s_dur, *s_busca, *s_q;
static Fl_Output *o_bat, *o_estado, *o_salvos, *o_tempo;
static Fl_Button *b_play;
static Fl_Choice *c_modo, *c_ouvido;
static char salvos[256] = "";

static void atualizar_batimento() {
    char buf[64];
    snprintf(buf, sizeof(buf), "%.1f Hz", fabs(g.freq_dir - g.freq_esq));
    o_bat->value(buf);
}
static void cb_esq(Fl_Widget *, void *)   { g.freq_esq = s_esq->value(); atualizar_batimento(); }
static void cb_dir(Fl_Widget *, void *)   { g.freq_dir = s_dir->value(); atualizar_batimento(); }
static void cb_vol(Fl_Widget *, void *)   { g.volume = s_vol->value(); }
static void cb_bin(Fl_Widget *, void *)   { g.bin = s_bin->value(); }
static void cb_rui(Fl_Widget *, void *)   { g.ruido = s_rui->value(); }
static void cb_msk(Fl_Widget *, void *)   { g.mask = s_msk->value(); }
static void cb_dur(Fl_Widget *, void *)   { g.duracao = s_dur->value(); }
static void cb_busca(Fl_Widget *, void *) { g.freq_busca = s_busca->value(); }
static void cb_q(Fl_Widget *, void *)     { g.q = s_q->value(); }
static void cb_modo(Fl_Widget *, void *)  { g.modo = c_modo->value(); }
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

/* ---------- guardar / carregar configuração ---------- */
static void cfg_path(char *out, size_t n) {
    const char *h = getenv("HOME");
    snprintf(out, n, "%s/.musicoterapia.cfg", h ? h : ".");
}
static void cb_guardar(Fl_Widget *, void *) {
    char path[512]; cfg_path(path, sizeof(path));
    FILE *f = fopen(path, "w");
    if (!f) { o_estado->value("Erro a guardar config"); return; }
    fprintf(f, "%f %f %f %f %f %f %f %f %f %d %d\n",
            g.freq_esq, g.freq_dir, g.freq_busca, g.q, g.volume, g.bin,
            g.ruido, g.mask, g.duracao, g.modo, g.ouvido);
    fclose(f);
    o_estado->value("Config guardada");
}
static void sync_gui() {
    s_esq->value(g.freq_esq);  s_dir->value(g.freq_dir);
    s_busca->value(g.freq_busca); s_q->value(g.q);
    s_vol->value(g.volume);    s_bin->value(g.bin);
    s_rui->value(g.ruido);     s_msk->value(g.mask);
    s_dur->value(g.duracao);
    c_modo->value(g.modo);     c_ouvido->value(g.ouvido);
    atualizar_batimento();
}
static void cb_carregar(Fl_Widget *, void *) {
    char path[512]; cfg_path(path, sizeof(path));
    FILE *f = fopen(path, "r");
    if (!f) { o_estado->value("Sem config guardada"); return; }
    double a, b, c, d, e, bi, r, m, du; int mo, ou;
    if (fscanf(f, "%lf %lf %lf %lf %lf %lf %lf %lf %lf %d %d",
               &a, &b, &c, &d, &e, &bi, &r, &m, &du, &mo, &ou) == 11) {
        g.freq_esq = a; g.freq_dir = b; g.freq_busca = c; g.q = d;
        g.volume = e; g.bin = bi; g.ruido = r; g.mask = m; g.duracao = du;
        g.modo = (mo >= 0 && mo <= 2) ? mo : 0;
        g.ouvido = (ou >= 0 && ou <= 2) ? ou : 0;
        sync_gui();
        o_estado->value("Config carregada");
    } else {
        o_estado->value("Config inválida");
    }
    fclose(f);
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
    char buf[64];
    int e = (int)g.decorrido;
    if (g.modo == 0) {
        int d = (int)g.duracao;
        snprintf(buf, sizeof(buf), "%02d:%02d / %02d:%02d", e / 60, e % 60, d / 60, d % 60);
    } else {
        snprintf(buf, sizeof(buf), "%02d:%02d", e / 60, e % 60);
    }
    o_tempo->value(buf);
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
    Fl_Window *win = new Fl_Window(600, 690, "Musicoterapia - Sessão completa + Pesquisa de frequência");
    int y = 12, h = 24, lx = 15, sx = 200, sw = 385, gap = 6;

    new Fl_Box(lx, y, 180, h, "Modo:");
    c_modo = new Fl_Choice(sx, y, 300, h);
    c_modo->add("0 - Sessão completa (bin.+rosa+masc.)");
    c_modo->add("1 - Pesquisa de tom (sinusoide)");
    c_modo->add("2 - Pesquisa por ruído banda estreita");
    c_modo->value(0);
    c_modo->callback(cb_modo);
    y += h + gap + 4;

    new Fl_Box(lx, y, 570, h, "Camadas da sessão (modo 0)");
    y += h + gap;
    new Fl_Box(lx, y, 180, h, "Freq. esquerdo (Hz):");
    s_esq = mk(sx, y, sw, h, 50, 800, g.freq_esq, 0.5, cb_esq);
    y += h + gap;
    new Fl_Box(lx, y, 180, h, "Freq. direito (Hz):");
    s_dir = mk(sx, y, sw, h, 50, 800, g.freq_dir, 0.5, cb_dir);
    y += h + gap;
    new Fl_Box(lx, y, 180, h, "Batimento:");
    o_bat = new Fl_Output(sx, y, 120, h);
    o_bat->value("6.0 Hz");
    y += h + gap;
    new Fl_Box(lx, y, 180, h, "Nível binaural:");
    s_bin = mk(sx, y, sw, h, 0.0, 1.0, g.bin, 0.01, cb_bin);
    y += h + gap;
    new Fl_Box(lx, y, 180, h, "Nível ruído rosa:");
    s_rui = mk(sx, y, sw, h, 0.0, 0.5, g.ruido, 0.005, cb_rui);
    y += h + gap;
    new Fl_Box(lx, y, 180, h, "Nível mascaramento:");
    s_msk = mk(sx, y, sw, h, 0.0, 1.0, g.mask, 0.01, cb_msk);
    y += h + gap;
    new Fl_Box(lx, y, 180, h, "Volume geral:");
    s_vol = mk(sx, y, sw, h, 0.0, 0.8, g.volume, 0.005, cb_vol);
    y += h + gap;
    new Fl_Box(lx, y, 180, h, "Duração (s):");
    s_dur = mk(sx, y, sw, h, 30, 3600, g.duracao, 1, cb_dur);
    y += h + 14;

    new Fl_Box(lx, y, 570, h, "Frequência de mascaramento / pesquisa (modos 0, 1 e 2)");
    y += h + gap;
    new Fl_Box(lx, y, 180, h, "Ouvido:");
    c_ouvido = new Fl_Choice(sx, y, 150, h);
    c_ouvido->add("Ambos");
    c_ouvido->add("Esquerdo");
    c_ouvido->add("Direito");
    c_ouvido->value(0);
    c_ouvido->callback(cb_ouvido);
    y += h + gap;

    new Fl_Box(lx, y, 180, h, "Frequência (Hz):");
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

    new Fl_Box(lx, y, 180, h, "Largura Q (1-40):");
    s_q = mk(sx, y, sw, h, 1, 40, g.q, 0.5, cb_q);
    y += h + gap;

    b = new Fl_Button(lx, y, 170, h, "Anotar frequência");
    b->callback(cb_salvar);
    o_salvos = new Fl_Output(sx, y, sw, h);
    y += h + 14;

    b_play = new Fl_Button(lx, y, 110, 34, "Tocar");
    b_play->callback(cb_play);
    o_estado = new Fl_Output(lx + 120, y, 230, 34);
    o_estado->value("Parado");
    o_tempo = new Fl_Output(lx + 360, y, 130, 34);
    y += 44;

    b = new Fl_Button(lx, y, 150, h, "Guardar config");
    b->callback(cb_guardar);
    b = new Fl_Button(lx + 160, y, 150, h, "Carregar config");
    b->callback(cb_carregar);
    y += h + 10;

    new Fl_Box(lx, y, 570, 40,
        "Use fones estéreo. Comece com volume baixo e suba devagar.\n"
        "Uso auxiliar; não substitui avaliação médica/audiológica.");

    win->end();
    win->show(argc, argv);

    pthread_t th;
    pthread_create(&th, NULL, audio_thread, NULL);
    Fl::add_timeout(0.2, tick, NULL);
    return Fl::run();
}