/*
 * Wisp — desenho e animação.
 *
 * Três modos na mesma tela (tile 0):
 *   1. mascotes  — um por sessão do Claude, 1 a 4, dividindo o espaço
 *   2. repouso   — relógio + tempo, quando tudo está ocioso há tempo
 *   3. limites   — segunda página, acessível deslizando (tile 1)
 *
 * A rede só define o ESTADO ALVO. Um lv_timer interpola a cada quadro, então
 * nenhuma troca corta. O timer roda dentro da task do LVGL, que JÁ segura o
 * mutex — chamar bsp_display_lock() lá dentro seria deadlock.
 */

#include <string.h>
#include <stdio.h>
#include <math.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "lvgl.h"
#include "bsp/esp-bsp.h"
#include "esp_mmap_assets.h"
#include "esp_lv_decoder.h"
#include "ui.h"
#include "provider_icons.h"

static const char *TAG = "ui";

/* ————————————————————————————————————————————————
 *  Mascotes de imagem, vindos da particao `storage`
 *
 *  Os PNG sao empacotados no build e ficam MAPEADOS na flash — o ponteiro
 *  aponta direto para os bytes, sem copia para a RAM. Isso importa muito
 *  aqui: a RAM interna e o recurso mais escasso desta placa, e ja chegou a
 *  4,7KB de minimo historico.
 *
 *  Os assets sao acessados por INDICE, em ordem alfabetica — ver IDX abaixo.
 *
 *  SOBRE O CHECKSUM, que ja custou tempo a duas pessoas: nao passamos nenhum, e
 *  isso e deliberado. Este componente gera um `mmap_generate_storage.h` com o
 *  valor certo, mas quando o binario comeca com o magic "MMAP" — o formato atual
 *  — ele usa o checksum do PROPRIO cabecalho e IGNORA o que vem na config
 *  (esp_mmap_assets.c: `stored_chksum = header.checksum`; a config so entra no
 *  fallback do formato legado). Havia um 23455 fixo aqui que nao validava nada e
 *  contradizia o header gerado depois que a arte mudou: numero magico inerte
 *  parece verificacao e nao e. Zero diz a verdade — quem valida e o binario. */
#define ASSETS_QTD      8

/* Ordem alfabetica dos arquivos na particao, mapeada para os nossos estados. */
static const int IDX[WISP_COUNT] = {
    [WISP_IDLE]      = 3,   /* idle    */
    [WISP_WORKING] = 7,   /* working */
    [WISP_TOOL]  = 5,   /* tool    */
    [WISP_ASKING] = 0,   /* asking  */
    [WISP_WAITING]   = 6,   /* waiting */
    [WISP_DONE]   = 1,   /* done    */
    [WISP_ERROR]        = 2,   /* error   */
    [WISP_OFFLINE]    = 4,   /* offline */
};

static mmap_assets_handle_t s_assets;
static lv_image_dsc_t s_dsc[WISP_COUNT];
static bool s_tem_fotos = false;

static void carregar_fotos(void)
{
    esp_lv_decoder_handle_t dec = NULL;
    if (esp_lv_decoder_init(&dec) != ESP_OK) {
        ESP_LOGW(TAG, "decoder nao subiu — segue no vetor");
        return;
    }
    const mmap_assets_config_t cfg = {
        .partition_label = "storage",
        .max_files = ASSETS_QTD,
        .checksum = 0,        /* ver a nota acima: o binario e quem manda */
        .flags = {.mmap_enable = true},
    };
    if (mmap_assets_new(&cfg, &s_assets) != ESP_OK) {
        ESP_LOGW(TAG, "particao de mascotes nao abriu — segue no vetor");
        return;
    }
    for (int e = 0; e < WISP_COUNT; e++) {
        int i = IDX[e];
        const uint8_t *dados = mmap_assets_get_mem(s_assets, i);
        /* get_size conta os 2 bytes de magic do empacotador, que o get_mem ja
         * pulou — sem descontar, sobra lixo no fim de cada imagem. */
        int tam = mmap_assets_get_size(s_assets, i) - 2;
        if (!dados || tam <= (int) sizeof(lv_image_header_t)) return;

        /* RGB565A8 CRU, convertido no build. Sem decodificacao: o LVGL le
         * direto da flash mapeada.
         *
         * A primeira versao usava RAW_ALPHA, que decodifica PNG em tempo de
         * execucao. Medido: FPS caiu de 62 para 1-7 e a RAM interna chegou a
         * 12 bytes de minimo historico. Nesta placa nao ha folga para
         * decodificar imagem — a conversao tem que acontecer antes.
         *
         * O .bin comeca com o cabecalho do LVGL: 12 bytes com magic, formato,
         * largura, altura e stride. ELE NAO E PIXEL. Apontar `data` para o
         * inicio do arquivo desloca o plano de cor em 6 pixels (12 bytes a 2
         * por pixel) e o alfa em 12, porque o LVGL acha o alfa somando
         * stride*h ao mesmo ponteiro. Na tela isso aparece como o boneco
         * cortado de um lado e reaparecendo do outro, com as bordas picotadas
         * — a cor e o alfa fora de fase entre si.
         *
         * Ler o cabecalho do proprio arquivo, em vez de reescrever 236 aqui,
         * tira a medida do codigo de quebra: trocar a arte por outra
         * resolucao deixa de exigir uma edicao que ninguem lembra de fazer. */
        memcpy(&s_dsc[e].header, dados, sizeof(lv_image_header_t));
        s_dsc[e].data      = dados + sizeof(lv_image_header_t);
        s_dsc[e].data_size = tam - sizeof(lv_image_header_t);

        if (s_dsc[e].header.magic != LV_IMAGE_HEADER_MAGIC ||
            s_dsc[e].header.cf != LV_COLOR_FORMAT_RGB565A8) {
            ESP_LOGW(TAG, "asset %d nao e RGB565A8 do LVGL — segue no vetor", i);
            return;
        }
    }
    s_tem_fotos = true;
    ESP_LOGI(TAG, "mascotes de imagem carregados (%d estados)", WISP_COUNT);
}

/* 16ms para acompanhar o refresh do LVGL (LV_DEF_REFR_PERIOD=15). Com 33ms a
 * luz só se movia em metade dos quadros e parecia travada. */
#define PERIODO_MS 16
#define QTD_INTERROG 3
#define PISCADA_MS 170

/* ——— paleta por estado ——— */
typedef struct { uint8_t r, g, b, dr, dg, db; } cor_t;

/* O corpo do computador nao muda de cor — quem muda e a TELA, como num
 * monitor de verdade. Isso e mais fiel ao personagem e mais legivel: a cor
 * chega como LUZ vindo de dentro, nao como o boneco inteiro trocando de
 * tinta. */
#define C_CARCACA_T lv_color_make(238, 230, 210)
#define C_CARCACA_B lv_color_make(206, 194, 172)

static const cor_t COR[WISP_COUNT] = {
    [WISP_IDLE]      = {232, 132,  90, 176,  78,  52},
    [WISP_WORKING] = {232, 132,  90, 176,  78,  52},
    [WISP_TOOL]  = {232, 152,  82, 172,  96,  44},
    [WISP_ASKING] = {186, 142, 234, 122,  84, 172},
    [WISP_WAITING]   = {232, 193,  90, 168, 132,  48},
    [WISP_DONE]   = { 95, 207, 142,  52, 132,  90},
    [WISP_ERROR]        = { 96, 150, 205,  58,  96, 140},
    [WISP_OFFLINE]    = { 90,  99, 112,  52,  58,  68},
};

/* Texto EXIBIDO em inglês: as Montserrat do LVGL não têm acento. */
static const char *NOME[WISP_COUNT] = {
    [WISP_IDLE] = "idle",        [WISP_WORKING] = "thinking",
    [WISP_TOOL] = "working", [WISP_ASKING] = "asking you",
    [WISP_WAITING] = "needs you",[WISP_DONE] = "done",
    [WISP_ERROR] = "failed",        [WISP_OFFLINE] = "offline",
};

/* Alvos por estado. As medidas do olho são para o mascote em tamanho cheio;
 * com várias sessões elas são escaladas proporcionalmente. */
/* Bocas. A curvatura e o que separa contentamento de aflicao. */
typedef enum { BOCA_SORRISO, BOCA_SORRISAO, BOCA_PEQUENA, BOCA_O,
               BOCA_RETA, BOCA_ONDA } boca_t;

typedef struct {
    int16_t olho_alt, olho_dx, olho_dy;
    uint8_t respira;
    uint8_t orbita;      /* 0 = luz parada, 255 = órbita rápida */
    bool    interrog;
    /* —— expressao ——
     * sobrancelha: angulo em graus. Positivo levanta a ponta EXTERNA, que le
     * como surpresa; negativo abaixa, que le como concentracao. Com
     * `sob_invertida` quem sobe e a ponta INTERNA — e essa e a diferenca
     * entre parecer bravo e parecer preocupado. */
    int16_t sob_ang;
    int16_t sob_dy;
    bool    sob_invertida;
    boca_t  boca;
    int16_t olhar_x, olhar_y;   /* direcao da pupila, -100 a 100 */
    bool    olhos_felizes;      /* arcos para cima, o sorriso que mora no olho */
} alvo_t;

static const alvo_t ALVO[WISP_COUNT] = {
    /*                 alt  dx   dy  resp orb interr | sob_ang dy inv | boca         olhar_x y | felizes */
    [WISP_IDLE]      = {40,  0,  -6,  6,  20, false,        0,  0, false, BOCA_SORRISO,   0,   0, false},
    [WISP_WORKING] = {36,  0,  -2,  4, 170, false,       -6,  4, false, BOCA_PEQUENA,  45, -50, false},
    [WISP_TOOL]  = {24, -4,   4,  3, 255, false,      -16, -5, false, BOCA_PEQUENA,   0,  15, false},
    [WISP_ASKING] = {46,  0,  -9,  7,   0, true,        14, 10, false, BOCA_O,         0, -10, false},
    [WISP_WAITING]   = {44,  0,  -8, 10,  60, false,       20,  8, false, BOCA_ONDA,      0,  10, false},
    [WISP_DONE]   = {12,  0,  -2,  9,  40, false,        8,  6, false, BOCA_SORRISAO,  0,   0, true },
    [WISP_ERROR]        = {32,  0,   6,  3,  25, false,      -22,  2, true,  BOCA_ONDA,      0,  25, false},
    [WISP_OFFLINE]    = { 8,  0,   0,  2,   0, false,        0, -3, false, BOCA_RETA,      0,   0, false},
};

/* ————————————————————————————————————————————————
 *  Um mascote = uma sessão do Claude
 * ———————————————————————————————————————————————— */
typedef struct {
    lv_obj_t *corpo, *olho[2], *wisp, *detail, *project;
    /* Rosto: o que estava faltando para os oito estados nao serem o mesmo
     * boneco em oito cores. Olho vira BRANCO com pupila e brilho; sobrancelha
     * e boca entram porque e nelas que a expressao mora. */
    lv_obj_t *pupila[2], *brilho[2], *sobrancelha[2], *boca, *chama;
    lv_obj_t *tela, *braco[2];       /* carcaca de computador */
    lv_obj_t *moldura, *luz, *scan[2], *topo;  /* profundidade */
    lv_obj_t *foto;          /* mascote de imagem; NULL = desenhado */
    lv_obj_t *provider_badge;
    int16_t p_boca, p_esc;   /* guardas do rosto: estado e escala */
    /* Pontos da sobrancelha. lv_line guarda o PONTEIRO, nao copia — se este
     * array sair de escopo, o LVGL desenha lixo. Por isso vive aqui. */
    lv_point_precise_t sob_pts[2][2];
    wisp_state_t alvo, anterior;
    int16_t olho_alt, olho_dx, olho_dy;
    int16_t p_alt, p_dx, p_dy;          /* guardas: só redesenha se mudou */
    float   ang, vel;                    /* órbita acumulada da luz */
    uint32_t prox_piscada, inicio_piscada;
    int16_t  d;                          /* diâmetro atual do corpo */
    char    ult_detalhe[40], ult_projeto[28];
    char    ult_provider[8];
} mascote_t;

static mascote_t g_m[WISP_MAX_SESSIONS];
static int g_qtd = 1;

/* Interrogações e rodapé global só existem no modo de sessão única: com a
 * tela dividida não há espaço, e detalhe demais em miniatura vira ruído. */
static lv_obj_t *g_interrog[QTD_INTERROG];

/* —— modo repouso —— */
static lv_obj_t *g_hora, *g_dia, *g_temp, *g_cond, *g_maxmin, *g_icone;

/* —— bateria ——
 * Fica FORA da lista de objetos do repouso de proposito: e o unico elemento
 * que vale nos dois modos. Mascote na tela ou relogio na tela, a pergunta
 * "da para ficar sem cabo?" continua valendo. */
static lv_obj_t *g_bateria;
static bool g_em_repouso = false;
static char g_icone_atual[12] = "";

/* —— painel de limites (tile 1) —— */
#define MAX_BARRAS 4          /* limites por pagina: o bridge manda ate 4 em cada */
/* Cartoes. Nas telas de 480 sao 4, e as duas paginas se revezam neles pelo
 * deslize. No painel unico as duas paginas cabem de uma vez: 8. Os arrays nascem
 * do tamanho maior, mas so os g_qtd_cards primeiros viram objeto — as placas sem
 * folga de RAM nao pagam pelos outros quatro. */
#define MAX_CARTOES (2 * MAX_BARRAS)
static int g_qtd_cards = MAX_BARRAS;
static lv_obj_t *g_tile_painel;
/* O tileview e os tiles em ordem, para os botoes navegarem. Guardar a LISTA,
 * e nao so um indice nosso, porque o dedo tambem troca de tela: um contador
 * proprio dessincronizaria na primeira deslizada. A verdade e sempre o tile
 * ativo no momento da consulta. */
static lv_obj_t *g_tv;
static lv_obj_t *g_telas[2];
#define QTD_TELAS ((int) (sizeof(g_telas) / sizeof(g_telas[0])))
static lv_obj_t *g_bar_rotulo[MAX_CARTOES], *g_bar_pct[MAX_CARTOES];
static lv_obj_t *g_bar[MAX_CARTOES], *g_bar_reset[MAX_CARTOES];
static lv_obj_t *g_bar_ritmo[MAX_CARTOES];   /* veu de ritmo medio sobre a barra */
static lv_obj_t *g_bar_marca[MAX_CARTOES];   /* par de tiques na ponta do veu */
static lv_obj_t *g_card[MAX_CARTOES];
static lv_obj_t *g_frescor, *g_titulo_limites;
static lv_font_t g_fonte_tag;
/* Reutiliza os mesmos widgets nas duas paginas: o C6 nao tem PSRAM. */
static wisp_limit_t (*g_limites)[MAX_BARRAS];
static int g_qtd_limites[2], g_idade_limites[2] = {-1, -1};
static bool g_limites_extras;
static void atualizar_limites(void);

static void gesto_limites(lv_event_t *ev)
{
    /* Mede o arrasto completo, sem depender da velocidade minima do gesto
     * LVGL ou do objeto que capturou o toque dentro do tileview. */
    static lv_point_t inicio;
    static bool no_painel;
    lv_indev_t *indev = lv_event_get_current_target(ev);
    lv_event_code_t code = lv_event_get_code(ev);
    if (code == LV_EVENT_PRESSED) {
        no_painel = lv_tileview_get_tile_active(g_tv) == g_tile_painel;
        lv_indev_get_point(indev, &inicio);
        return;
    }
    if (code != LV_EVENT_RELEASED || !no_painel) return;
    no_painel = false;
    if (lv_tileview_get_tile_active(g_tv) != g_tile_painel) return;
    lv_point_t fim;
    lv_indev_get_point(indev, &fim);
    int dx = fim.x - inicio.x, dy = fim.y - inicio.y;
    if (LV_ABS(dy) < 45 || LV_ABS(dy) <= LV_ABS(dx) * 2) return;
    bool extras = g_limites_extras;
    if (dy > 0 && g_qtd_limites[1] > 0) extras = true;
    else if (dy < 0) extras = false;
    if (extras == g_limites_extras) return;
    g_limites_extras = extras;
    atualizar_limites(); /* callback ja roda com o mutex do LVGL */
    ESP_LOGI(TAG, "limits page: %s", extras ? "extra" : "main");
}

/* —— medidas do painel de limites ——
 * Cada limite e um cartao: porcentagem grande a esquerda, pilula com o nome a
 * direita, barra grossa e o reset embaixo. Os numeros fecham para caber QUATRO
 * cartoes na tela: 4*88 + 3*8 de respiro = 376, dentro dos 378 que sobram
 * entre o titulo e o rodape. */
#define CARD_X    24
#define CARD_L    432
#define CARD_A    96
#define CARD_GAP  24    /* respiro entre cartoes; cai para CARD_GAP_MIN com quatro */
#define CARD_GAP_MIN 8
#define CARD_PAD  14
#define BARRA_A   14    /* era 8: a barra e o que se le de longe */
#define RITMO_TIQUE_L 2 /* largura do tique opaco na ponta do veu de ritmo */
#define PAINEL_Y0 46    /* primeira linha util, logo abaixo do titulo */
#define PAINEL_Y1 440   /* ultima linha util com rodape na tela */
#define PAINEL_Y1_CHEIO 466  /* ate onde vai quando o rodape sai de cena */

/* Largura do cartao: CARD_L nas telas de 480; no painel unico sai da largura da
 * coluna, em duas colunas de cartoes. Variavel porque a barra e o veu de ritmo
 * medem a trilha por ela. */
static int g_card_l = CARD_L;

/* —— painel unico ——
 * Tela com espaco para tudo AO MESMO TEMPO: o mascote, os limites, uma coluna
 * de addons e uma faixa embaixo. Decidido no ui_create pelo tamanho que o LVGL
 * reporta, nunca pelo chip — ver board.h. */
static bool g_painel_unico;
static int g_painel_a;            /* altura da coluna de limites */
static lv_obj_t *g_col_addons;    /* relogio, tempo, agenda e os botoes de macro */
static int32_t g_col_addons_w, g_col_addons_h;
static lv_obj_t *g_faixa;         /* embaixo: o Spotify, ou o pedido de permissao */
static int32_t g_faixa_w, g_faixa_h;
/* Cabe o quadro de 480 do mascote, mais duas colunas, e uma faixa embaixo?
 * Entao e o painel unico. */
#define PAINEL_MIN_LONGO 1100
#define PAINEL_MIN_CURTO 680
/* Altura da faixa do player. Era 240; pedido em uso: player mais baixo, capa e
 * letra menores. 176 = capa de 128 com respiro, num cartao de 160. */
#define FAIXA_A 176

static uint32_t g_refrescos, g_ultima_medida;

/* ————————————————————————————————————————————————
 *  Ícones de tempo, desenhados por primitivas
 * ———————————————————————————————————————————————— */
#define C_SOL    lv_color_make(240, 176,  72)
#define C_LUA    lv_color_make(226, 232, 242)
#define C_NUVEM  lv_color_make(150, 160, 176)
#define C_CHUVA  lv_color_make(104, 162, 214)

/* lv_obj_create devolve o objeto CLICAVEL por padrao, e objeto clicavel
 * captura o arrasto antes que ele chegue ao tileview — que e quem rola para
 * o painel de limites. Como a tela e coberta por corpos, olhos e luzes,
 * bastava um deles clicavel para o deslize morrer. Tudo que e decoracao
 * passa por aqui. */
static void so_decoracao(lv_obj_t *o)
{
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(o, LV_OBJ_FLAG_EVENT_BUBBLE);   /* gesto sobe para o pai */
}

static lv_obj_t *disco(lv_obj_t *pai, int d, lv_color_t cor, int x, int y)
{
    lv_obj_t *o = lv_obj_create(pai);
    lv_obj_set_size(o, d, d);
    lv_obj_set_style_radius(o, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_bg_color(o, cor, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    so_decoracao(o);
    lv_obj_align(o, LV_ALIGN_CENTER, x, y);
    return o;
}

static lv_obj_t *barra(lv_obj_t *pai, int w, int h, lv_color_t cor, int x, int y)
{
    lv_obj_t *o = lv_obj_create(pai);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, h < w ? h / 2 : w / 2, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_bg_color(o, cor, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    so_decoracao(o);
    lv_obj_align(o, LV_ALIGN_CENTER, x, y);
    return o;
}

static void nuvem(lv_obj_t *p, int dx, int dy, lv_color_t c)
{
    disco(p, 34, c, dx - 16, dy);
    disco(p, 46, c, dx + 4,  dy - 8);
    disco(p, 30, c, dx + 24, dy + 2);
    barra(p, 74, 26, c, dx + 4, dy + 10);
}

static void montar_icone(const char *nome)
{
    lv_obj_clean(g_icone);
    if (!nome || !*nome) return;

    const bool tem_lua = strstr(nome, "moon") != NULL;
    const bool tem_sol = strstr(nome, "sun")  != NULL;

    if (!strcmp(nome, "sun") || !strcmp(nome, "moon")) {
        if (tem_sol) {
            disco(g_icone, 52, C_SOL, 0, 0);
            barra(g_icone, 10, 34, C_SOL,  0, -44);
            barra(g_icone, 10, 34, C_SOL,  0,  44);
            barra(g_icone, 34, 10, C_SOL, -44,  0);
            barra(g_icone, 34, 10, C_SOL,  44,  0);
            barra(g_icone, 10, 22, C_SOL, -31, -31);
            barra(g_icone, 10, 22, C_SOL,  31,  31);
            barra(g_icone, 22, 10, C_SOL,  31, -31);
            barra(g_icone, 22, 10, C_SOL, -31,  31);
        } else {
            /* Crescente: disco cheio + disco preto deslocado. Só funciona
             * porque é AMOLED — o preto tem o pixel desligado e vira recorte
             * de verdade, não uma mancha escura. */
            disco(g_icone, 62, C_LUA, 0, 0);
            disco(g_icone, 54, lv_color_black(), 18, -8);
        }
        return;
    }

    if (tem_sol || tem_lua) {
        if (tem_sol) {
            disco(g_icone, 38, C_SOL, 20, -22);
            barra(g_icone, 8, 20, C_SOL, 20, -50);
            barra(g_icone, 20, 8, C_SOL, 48, -22);
        } else {
            disco(g_icone, 40, C_LUA, 22, -22);
            disco(g_icone, 34, lv_color_black(), 34, -30);
        }
        nuvem(g_icone, -6, 14, C_NUVEM);
        return;
    }

    nuvem(g_icone, 0, !strcmp(nome, "cloud") ? 0 : -12, C_NUVEM);

    if (!strcmp(nome, "rain")) {
        for (int i = 0; i < 3; i++)
            barra(g_icone, 7, 22, C_CHUVA, -24 + i * 24, 34);
    } else if (!strcmp(nome, "snow")) {
        for (int i = 0; i < 3; i++)
            disco(g_icone, 12, C_LUA, -24 + i * 24, 34);
    } else if (!strcmp(nome, "storm")) {
        barra(g_icone, 12, 30, lv_color_make(240, 200, 80), -4, 30);
        barra(g_icone, 12, 22, lv_color_make(240, 200, 80),  8, 42);
    }
}

/* ————————————————————————————————————————————————
 *  Layout: quantos mascotes, de que tamanho, onde
 * ———————————————————————————————————————————————— */
typedef struct { int16_t d, x, y; const lv_font_t *f_det, *f_proj; } vaga_t;

/* Uma sessão ocupa a tela toda; a partir de duas, divide.
 * 3 e 4 usam a mesma grade 2x2 — com 3, a última vaga fica vazia, que é
 * melhor do que uma fileira de três achatados. */
static void vaga_de(int total, int i, vaga_t *v)
{
    if (total <= 1) {
        /* 306px, e a conta vertical fecha justa — por isso esta escrita.
         *
         * A arte em assets/ tem exatamente esse tamanho, e os dois numeros andam
         * juntos: o objeto da foto recebe v.d como tamanho, e imagem MAIOR que o
         * objeto sai CORTADA, nao reduzida. Mexer em um sem o outro corta o
         * mascote ou deixa moldura vazia em volta dele.
         *
         * Centrado em 190 (y=-50) ocupa 37..343; o detalhe cai em 369 e a lista
         * de sessoes comeca em 395 — quatro linhas de 19 terminam em 471, com 9px
         * de sobra. Os 37px de folga no topo sao deliberados: a moldura come a
         * beirada do vidro, mais ainda nos cantos arredondados.
         *
         * Vale para as duas placas: a tela e a mesma 480x480 nas duas. */
        *v = (vaga_t){306, 0, -50, &lv_font_montserrat_32, &lv_font_montserrat_20};
    } else if (total == 2) {
        *v = (vaga_t){178, (i == 0 ? -118 : 118), -10,
                      &lv_font_montserrat_24, &lv_font_montserrat_16};
    } else {
        const int16_t px[4] = {-118, 118, -118, 118};
        const int16_t py[4] = {-118, -118, 108, 108};
        *v = (vaga_t){140, px[i], py[i],
                      &lv_font_montserrat_20, &lv_font_montserrat_16};
    }
}

static void aplicar_layout(int total)
{
    for (int i = 0; i < WISP_MAX_SESSIONS; i++) {
        mascote_t *m = &g_m[i];
        bool ativo = i < total;
        /* chama entra na lista: ela e IRMA do corpo, nao filha. Olhos e
         * boca somem junto com o corpo por serem filhos; a chama nao,
         * e ficaria pairando sozinha sobre o relogio. */
        lv_obj_t *objs[] = {m->corpo, m->wisp, m->detail, m->project,
                            m->chama, m->foto, m->braco[0], m->braco[1], m->provider_badge};
        for (size_t k = 0; k < sizeof(objs) / sizeof(objs[0]); k++) {
            if (!objs[k]) continue;
            if (ativo) lv_obj_remove_flag(objs[k], LV_OBJ_FLAG_HIDDEN);
            else       lv_obj_add_flag(objs[k], LV_OBJ_FLAG_HIDDEN);
        }
        if (!ativo) continue;

        vaga_t v; vaga_de(total, i, &v);
        lv_obj_align(m->provider_badge, LV_ALIGN_CENTER,
                     v.x + v.d / 3, v.y + v.d / 3);
        /* Com foto, o boneco desenhado inteiro sai de cena. Deixar os dois
         * visiveis nao daria um hibrido, daria olhos flutuando sobre a
         * imagem. */
        if (m->foto) {
            /* Some TUDO que era desenhado, inclusive a chama — ela pertencia
             * a luz organica e sobre um computador nao quer dizer nada. */
            lv_obj_t *desenho[] = {m->corpo, m->wisp, m->chama,
                                   m->braco[0], m->braco[1]};
            for (size_t k = 0; k < 5; k++)
                lv_obj_add_flag(desenho[k], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_size(m->foto, v.d, v.d);
            lv_obj_align(m->foto, LV_ALIGN_CENTER, v.x, v.y);
        }
        m->d = v.d;
        /* Carcaca: quadrada com cantos generosos — o Macintosh original.
         * A tela ocupa 70% dela e fica deslocada para cima, deixando embaixo
         * a faixa onde ficaria o drive de disquete. */
        lv_obj_set_size(m->corpo, v.d, v.d);
        lv_obj_set_style_radius(m->corpo, v.d * 22 / 100, 0);
        lv_obj_align(m->corpo, LV_ALIGN_CENTER, v.x, v.y);

        int16_t td = v.d * 70 / 100, th = td * 82 / 100;
        int16_t ty = -v.d * 6 / 100, tr = td * 12 / 100;

        /* Moldura 4% maior que a tela e 2% mais baixa: a sobra aparece so em
         * cima, que e onde a sombra de um vao afundado cai. */
        lv_obj_set_size(m->moldura, td + v.d * 5 / 100, th + v.d * 5 / 100);
        lv_obj_set_style_radius(m->moldura, tr + v.d * 2 / 100, 0);
        lv_obj_align(m->moldura, LV_ALIGN_CENTER, 0, ty - v.d * 1 / 100);

        lv_obj_set_size(m->tela, td, th);
        lv_obj_set_style_radius(m->tela, tr, 0);
        lv_obj_align(m->tela, LV_ALIGN_CENTER, 0, ty);

        /* Luz: cobre o terco superior da tela e some para baixo. */
        lv_obj_set_size(m->luz, td, th * 62 / 100);
        lv_obj_set_style_radius(m->luz, tr, 0);
        lv_obj_align(m->luz, LV_ALIGN_TOP_MID, 0, 0);

        int16_t sh = v.d / 90; if (sh < 1) sh = 1;
        for (int i = 0; i < 2; i++) {
            lv_obj_set_size(m->scan[i], td, sh);
            lv_obj_align(m->scan[i], LV_ALIGN_CENTER, 0,
                         (i == 0 ? -1 : 1) * th * 26 / 100);
        }

        /* Faixa de luz no topo da carcaca, acompanhando o arredondamento. */
        lv_obj_set_size(m->topo, v.d * 72 / 100, v.d * 26 / 100);
        lv_obj_set_style_radius(m->topo, v.d * 13 / 100, 0);
        lv_obj_align(m->topo, LV_ALIGN_TOP_MID, 0, v.d * 4 / 100);

        /* Bracos: menores, mais baixos e da cor da SOMBRA da carcaca. Antes
         * eram claros e do tamanho de asas — pareciam algodao colado. */
        int16_t bl = v.d * 10 / 100, bh = v.d * 20 / 100;
        for (int b = 0; b < 2; b++) {
            lv_obj_set_size(m->braco[b], bl, bh);
            lv_obj_set_style_radius(m->braco[b], bl / 2, 0);
            lv_obj_align(m->braco[b], LV_ALIGN_CENTER,
                         v.x + (b == 0 ? -1 : 1) * (v.d / 2 + bl / 4),
                         v.y + v.d * 22 / 100);
        }

        lv_obj_set_style_text_font(m->detail, v.f_det, 0);
        lv_obj_align(m->detail, LV_ALIGN_CENTER, v.x, v.y + v.d / 2 + 26);
        /* O rotulo de projeto e uma LISTA: uma linha por sessao, ate quatro.
         *
         * Ancorada pelo TOPO, nao pelo centro. Com LV_ALIGN_CENTER um label que
         * cresce se abre para os dois lados, e a primeira linha sobe ate encostar
         * no detalhe. Do topo, a lista cresce para baixo, que e onde sobra
         * espaco.
         *
         * A fonte comeca em 24 e quem manda nela e a QUANTIDADE de sessoes, no
         * update — ver a nota la. Aqui fica o caso de uma sessao, que e o comum.
         *
         * line_space -1 comprime as linhas de 20 para 19px. Parece detalhe e e o
         * que garante a quarta linha dentro da tela. */
        lv_obj_set_style_text_font(m->project, &lv_font_montserrat_24, 0);
        lv_obj_set_style_text_align(m->project, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_line_space(m->project, -1, 0);
        lv_obj_align(m->project, LV_ALIGN_TOP_MID, v.x, 240 + v.y + v.d / 2 + 52);

        m->p_alt = -1;   /* força reposicionar os olhos na nova escala */
    }
    /* Interrogações e órbita larga só cabem com um mascote só. */
    for (int k = 0; k < QTD_INTERROG; k++)
        lv_obj_add_flag(g_interrog[k], LV_OBJ_FLAG_HIDDEN);
}

wisp_state_t ui_state_from_text(const char *s)
{
    if (!s) return WISP_IDLE;
    if (!strcmp(s, "working")) return WISP_WORKING;
    if (!strcmp(s, "tool"))    return WISP_TOOL;
    if (!strcmp(s, "asking"))  return WISP_ASKING;
    if (!strcmp(s, "waiting")) return WISP_WAITING;
    if (!strcmp(s, "done"))    return WISP_DONE;
    if (!strcmp(s, "error"))   return WISP_ERROR;
    return WISP_IDLE;
}

static inline int16_t aproximar(int16_t atual, int16_t alvo, int passo)
{
    int16_t d = alvo - atual;
    if (d == 0) return atual;
    int16_t inc = d / passo;
    return inc ? atual + inc : alvo;
}

static void ao_refrescar(lv_event_t *e) { (void) e; g_refrescos++; }

/* ————————————————————————————————————————————————
 *  Animação
 * ———————————————————————————————————————————————— */
static void animar_um(mascote_t *m, uint32_t agora, bool sozinho)
{
    const alvo_t *A = &ALVO[m->alvo];

    /* Com foto, o quadro a quadro nao existe.
     *
     * A respiracao a 60fps foi feita para um boneco DESENHADO: era ela que
     * dava vida a formas geometricas. Uma imagem ja e o personagem inteiro, e
     * so precisa mudar quando o estado muda.
     *
     * Manter o laco rodando custava caro: cada quadro reinvalidava uma imagem
     * de 236x236 com alfa, que atravessa o buffer de 8 linhas em 30 tiras.
     * Medido: 6 FPS e 1,6KB de RAM interna no minimo. Parando o laco, a tela
     * simplesmente fica quieta ate ter noticia nova — que e o comportamento
     * certo para um indicador de status. */
    if (m->foto) {
        if (m->p_boca != m->alvo || m->p_esc != (int16_t) m->d) {
            m->p_boca = m->alvo;
            m->p_esc  = m->d;
            lv_image_set_src(m->foto, &s_dsc[m->alvo]);
        }
        return;
    }
    const cor_t *C = &COR[m->alvo];
    /* Escala das medidas do olho em relação ao mascote cheio (236px). */
    const int esc = m->d;

    /* Cor: troca direta. Interpolar repintava o corpo a cada passo, e cada
     * repintura varre a tela em faixas — 20 varreduras por transição viravam
     * listras visíveis. Uma varredura por mudança é o mínimo possível. */
    if (m->alvo != m->anterior) {
        m->anterior = m->alvo;
        /* A cor do estado e a LUZ da tela, nao a tinta do boneco. */
        lv_obj_set_style_bg_color(m->tela, lv_color_make(C->r, C->g, C->b), 0);
        lv_obj_set_style_bg_grad_color(m->tela, lv_color_make(C->dr, C->dg, C->db), 0);
    }

    /* Respiração vai nos OLHOS, não no corpo: qualquer mudança no corpo
     * invalida a área toda e o painel a entrega em faixas sequenciais,
     * desenhando costuras. Os olhos são pequenos e não têm esse custo. */
    float fase = (agora % 2600) / 2600.0f * 2.0f * (float) M_PI;
    int16_t respiro = (int16_t)(sinf(fase) * (A->respira / 2 + 1)) * esc / 236;

    /* Piscada por fase decorrida: fecha e abre simetricamente. */
    if (agora > m->prox_piscada) {
        m->inicio_piscada = agora;
        m->prox_piscada = agora + 3000 + (agora % 4000);
    }
    int16_t fechamento = 256;
    uint32_t dec = agora - m->inicio_piscada;
    if (m->inicio_piscada && dec < PISCADA_MS) {
        const uint32_t meio = PISCADA_MS / 2;
        fechamento = dec < meio ? 256 - (int16_t)(dec * 256 / meio)
                                : (int16_t)((dec - meio) * 256 / meio);
    }

    m->olho_alt = aproximar(m->olho_alt, A->olho_alt, 6);
    m->olho_dx  = aproximar(m->olho_dx,  A->olho_dx,  6);
    m->olho_dy  = aproximar(m->olho_dy,  A->olho_dy,  6);

    int16_t alt = m->olho_alt * fechamento / 256 * esc / 236;
    int16_t larg = 25 * esc / 236;
    if (alt < 2) alt = 2;
    if (larg < 6) larg = 6;
    int16_t dx = m->olho_dx * esc / 236, dy = (m->olho_dy + respiro) * esc / 236;

    if (alt != m->p_alt || dx != m->p_dx || dy != m->p_dy) {
        m->p_alt = alt; m->p_dx = dx; m->p_dy = dy;

        /* SO o branco do olho muda por quadro.
         *
         * Esta guarda dispara quase todo quadro, porque `alt` acompanha a
         * respiracao. Na primeira versao do rosto eu coloquei pupila,
         * sobrancelha e chama aqui dentro — e as sobras voltaram na hora.
         * Objeto girado reposicionado 60 vezes por segundo, em modo parcial
         * com buffer de 16 linhas, deixa rastro: a invalidacao da posicao
         * antiga nao cobre o que a rotacao desenhou fora da caixa.
         *
         * O comentario no topo deste arquivo ja dizia isso, e eu passei por
         * cima dele. Fica registrado. */
        int16_t sep = 30 * esc / 236;
        for (int i = 0; i < 2; i++) {
            lv_obj_set_size(m->olho[i], larg, alt);
            lv_obj_align(m->olho[i], LV_ALIGN_CENTER,
                         (i == 0 ? -sep : sep) + dx, dy);
            /* A pupila some quando o olho fecha, senao vaza pela palpebra. */
            lv_obj_set_style_opa(m->pupila[i],
                                 alt > larg / 3 ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
        }
    }

    /* —— rosto: so muda quando o ESTADO ou a ESCALA mudam ——
     * Nada aqui precisa acompanhar a respiracao. Sobrancelha e boca sao
     * expressao, e expressao muda quando o Claude muda de estado, nao 60
     * vezes por segundo. */
    if (m->p_boca != m->alvo || m->p_esc != esc) {
        m->p_boca = m->alvo;
        m->p_esc  = esc;


        int16_t sep = 42 * esc / 236;
        int16_t lg  = 25 * esc / 236;
        int16_t rp  = lg * 52 / 100, rb = lg * 20 / 100;
        if (rp < 3) rp = 3;
        if (rb < 2) rb = 2;

        for (int i = 0; i < 2; i++) {
            int16_t ox = A->olhar_x * (lg / 3) / 100;
            int16_t oy = A->olhar_y * (lg / 3) / 100;
            lv_obj_set_size(m->pupila[i], rp, rp);
            lv_obj_align(m->pupila[i], LV_ALIGN_CENTER, ox, oy);
            lv_obj_set_size(m->brilho[i], rb, rb);
            lv_obj_align(m->brilho[i], LV_ALIGN_CENTER, -rp / 4, -rp / 4);

            /* A inclinacao vira diferenca de altura entre as duas pontas.
             * `externa` espelha o lado esquerdo; com sob_invertida quem sobe
             * e a ponta INTERNA — e e so isso que separa bravo de
             * preocupado. */
            int16_t sl = 46 * esc / 236, sh = 8 * esc / 236;
            if (sh < 2) sh = 2;
            int externa = (i == 0) ? -1 : 1;
            int giro = (A->sob_invertida ? -externa : externa) * A->sob_ang;
            int16_t queda = (int16_t)(sl * giro / 90);   /* aprox. de tan */
            m->sob_pts[i][0].x = 0;
            m->sob_pts[i][0].y = sh + queda / 2;
            m->sob_pts[i][1].x = sl;
            m->sob_pts[i][1].y = sh - queda / 2;
            lv_obj_set_style_line_width(m->sobrancelha[i], sh, 0);
            lv_line_set_points(m->sobrancelha[i], m->sob_pts[i], 2);
            lv_obj_align(m->sobrancelha[i], LV_ALIGN_CENTER,
                         (i == 0 ? -sep : sep),
                         -(A->olho_alt / 2) - (18 - A->sob_dy) * esc / 236);
        }

        int16_t bd, bw, a1, a2;

    /* —— boca ——
     * Um arco so, reposicionado. Angulos do LVGL: 0 grau aponta para as 3
     * horas e cresce no sentido horario, entao 90 e embaixo. Arco embaixo
     * curva para cima e vira sorriso; arco em cima vira aflicao. */
        switch (A->boca) {
            case BOCA_SORRISAO: bd = 74; bw = 9; a1 = 35;  a2 = 145; break;
            case BOCA_SORRISO:  bd = 62; bw = 7; a1 = 55;  a2 = 125; break;
            case BOCA_PEQUENA:  bd = 44; bw = 6; a1 = 68;  a2 = 112; break;
            case BOCA_O:        bd = 26; bw = 9; a1 = 0;   a2 = 359; break;
            case BOCA_ONDA:     bd = 58; bw = 7; a1 = 235; a2 = 305; break;
            default:            bd = 96; bw = 6; a1 = 82;  a2 = 98;  break;
        }
        int16_t dbd = bd * esc / 236, dbw = bw * esc / 236;
        if (dbw < 2) dbw = 2;
        lv_obj_set_size(m->boca, dbd, dbd);
        lv_obj_set_style_arc_width(m->boca, dbw, LV_PART_MAIN);
        lv_arc_set_bg_angles(m->boca, a1, a2);
        /* A onda e um arco de cima: sobe o objeto para a curva cair onde a
         * boca deve estar, em vez de ficar no meio do rosto. */
        int16_t by = (A->boca == BOCA_ONDA ? 58 : 30) * esc / 236;
        lv_obj_align(m->boca, LV_ALIGN_CENTER, 0, by);
    }

    /* Luz do topo: paira acima da cabeca e tremula. Morre no offline —
     * sem o outro lado, nao ha o que arder. */
    if (m->alvo == WISP_OFFLINE) {
        lv_obj_add_flag(m->chama, LV_OBJ_FLAG_HIDDEN);
    } else {
        /* Parada de proposito. Tremular era mover um objeto sobre o fundo a
         * cada quadro — mais uma fonte de rastro, pelo mesmo motivo das
         * sobrancelhas. Quem se mexe aqui e a luz em orbita, que ja da
         * o sinal de movimento. */
        int16_t cd = 16 * esc / 236;
        if (cd < 4) cd = 4;
        vaga_t vc; vaga_de(g_qtd, (int)(m - g_m), &vc);
        lv_obj_remove_flag(m->chama, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_size(m->chama, cd, cd * 3 / 2);
        lv_obj_set_style_radius(m->chama, cd / 2, 0);
        lv_obj_align(m->chama, LV_ALIGN_CENTER, vc.x, vc.y - esc / 2 - cd);
    }

    /* Luz: ângulo ACUMULADO e velocidade interpolada. Derivar de
     * (tempo % periodo) fazia a bolinha teleportar ao mudar de estado. */
    float vel_alvo = A->orbita / 255.0f * 5.0f;
    m->vel += (vel_alvo - m->vel) * 0.05f;
    m->ang += m->vel * (PERIODO_MS / 1000.0f);
    if (m->ang > 2.0f * (float) M_PI) m->ang -= 2.0f * (float) M_PI;

    if (A->orbita) {
        lv_obj_remove_flag(m->wisp, LV_OBJ_FLAG_HIDDEN);
        int rx = (esc * 152) / 236, ry = (esc * 94) / 236;
        vaga_t v; vaga_de(g_qtd, (int)(m - g_m), &v);
        lv_obj_align(m->wisp, LV_ALIGN_CENTER,
                     v.x + (int16_t)(cosf(m->ang) * rx),
                     v.y + (int16_t)(sinf(m->ang) * ry));
        lv_obj_set_style_bg_color(m->wisp, lv_color_make(C->r, C->g, C->b), 0);
    } else {
        lv_obj_add_flag(m->wisp, LV_OBJ_FLAG_HIDDEN);
    }

    /* Interrogações subindo: só no modo de sessão única. */
    if (sozinho && A->interrog) {
        for (int i = 0; i < QTD_INTERROG; i++) {
            lv_obj_remove_flag(g_interrog[i], LV_OBJ_FLAG_HIDDEN);
            uint32_t ciclo = (agora + i * 1000) % 3000;
            float sobe = ciclo / 3000.0f;
            lv_obj_align(g_interrog[i], LV_ALIGN_CENTER,
                         (int16_t)(sinf(sobe * 3.4f + i * 2.2f) * 24) + (i - 1) * 13,
                         -132 - (int16_t)(sobe * 96));
            lv_obj_set_style_opa(g_interrog[i],
                                 (lv_opa_t)(sinf(sobe * (float) M_PI) * 255), 0);
            lv_obj_set_style_text_color(g_interrog[i],
                                        lv_color_make(C->r, C->g, C->b), 0);
        }
    } else if (sozinho) {
        for (int i = 0; i < QTD_INTERROG; i++)
            lv_obj_add_flag(g_interrog[i], LV_OBJ_FLAG_HIDDEN);
    }
}

static void animar(lv_timer_t *t)
{
    (void) t;
    if (g_em_repouso) return;   /* mascotes escondidos: animar é desperdício */

    const uint32_t agora = lv_tick_get();
    for (int i = 0; i < g_qtd && i < WISP_MAX_SESSIONS; i++)
        animar_um(&g_m[i], agora, g_qtd == 1);

    if (agora - g_ultima_medida >= 5000) {
        ESP_LOGI(TAG, "FPS: %lu  (%d sessao/oes)",
                 (unsigned long)(g_refrescos * 1000 / (agora - g_ultima_medida)), g_qtd);
        g_refrescos = 0;
        g_ultima_medida = agora;
    }
}

/* ————————————————————————————————————————————————
 *  Construção
 * ———————————————————————————————————————————————— */
/* Cor pela FAIXA de uso, nao pelo campo `severity` do bridge.
 *
 * Cinco faixas de 20 pontos, percorrendo o espectro de frio para quente. A
 * leitura pretendida e periferica: da para saber onde se esta sem ler o numero,
 * e a passagem de amarelo para laranja marca a metade da segunda metade — o
 * ponto em que ainda da tempo de mudar de plano.
 *
 * O `severity` continua chegando do bridge e nao decide cor aqui. Quem diz qual
 * limite esta VALENDO e o campo `active`, e essa e outra pergunta — respondida
 * pela pilula acesa, nao pela cor da barra. */
static lv_color_t cor_do_pct(int pct)
{
    if (pct > 80) return lv_color_make(226,  74,  62);   /* vermelho        81-100 */
    if (pct > 60) return lv_color_make(240, 146,  58);   /* laranja          61-80 */
    if (pct > 40) return lv_color_make(238, 206,  70);   /* amarelo          41-60 */
    if (pct > 20) return lv_color_make(166, 214,  86);   /* verde-amarelado  21-40 */
    return lv_color_make(76, 200, 176);                  /* verde-azulado     0-20 */
}

/* Painel unico: o cartao se le de cima para baixo — de quem e o limite (selo),
 * quanto foi (porcentagem, com o reset na mesma linha de base, a direita) e a
 * barra inteira embaixo. Nas telas de 480 o selo divide a linha da
 * porcentagem; aqui ele tem a linha dele e nao colide com "100%" nem com
 * "Claude Weekly Fable".
 *
 * Os TAMANHOS sao os das placas de 480 (32/20/16). Houve uma versao com a
 * porcentagem em 48 e o reset em 24, e foi recusada em uso: "ta muito
 * grande, n tem pq ser tao grande". */
static void encaixar_cartao(int i, int32_t h)
{
    const bool alto = h >= 130;
    const lv_font_t *fp = alto ? &lv_font_montserrat_32 : &lv_font_montserrat_28;
    const lv_font_t *fr = &lv_font_montserrat_20;
    const int32_t ba = alto ? 16 : 14;                                  /* altura da barra */
    const int32_t sa = lv_font_get_line_height(&g_fonte_tag) + 10;      /* selo, com padding */
    const int32_t pa = lv_font_get_line_height(fp);
    const int32_t y0 = (h - (sa + 6 + pa + 12 + ba)) / 2;
    const int32_t yb = y0 + sa + 6 + pa - fp->base_line;                /* linha de base da % */
    lv_obj_set_height(g_card[i], h);
    lv_obj_align(g_bar_rotulo[i], LV_ALIGN_TOP_LEFT, CARD_PAD, y0);
    lv_obj_set_style_text_font(g_bar_pct[i], fp, 0);
    lv_obj_align(g_bar_pct[i], LV_ALIGN_TOP_LEFT, CARD_PAD, y0 + sa + 6);
    lv_obj_set_style_text_font(g_bar_reset[i], fr, 0);
    lv_obj_align(g_bar_reset[i], LV_ALIGN_TOP_RIGHT, -CARD_PAD,
                 yb - (lv_font_get_line_height(fr) - fr->base_line));
    lv_obj_set_height(g_bar[i], ba);
    lv_obj_set_style_radius(g_bar[i], ba / 2, 0);
    lv_obj_set_style_radius(g_bar[i], ba / 2, LV_PART_INDICATOR);
    lv_obj_align(g_bar[i], LV_ALIGN_TOP_LEFT, CARD_PAD, y0 + sa + 6 + pa + 12);
}

/* Empilha os cartoes CENTRADOS no espaco util.
 *
 * Chamado quando a quantidade de limites muda, e nao a cada consulta: com tres
 * limites (o caso comum — sessao de 5h, semana, semana Fable) um bloco ancorado
 * no topo deixaria um vazio grande sobre o rodape. Centrar custa uma conta.
 *
 * COM QUATRO LIMITES A CONTA NAO FECHA com o respiro cheio, e a saida esta
 * escrita aqui em vez de escondida num numero: o respiro cai para 8px e o
 * rodape de frescor sai de cena para o quarto cartao entrar. Some a informacao
 * menos urgente da tela (ha quanto tempo os numeros foram lidos) em favor de
 * nao esconder um limite inteiro. Quatro cartoes de 96 mais tres de 8 dao 408,
 * dentro dos 420 que sobram sem o rodape. */
static void posicionar_cards(int quantos)
{
    if (quantos < 1) quantos = 1;
    if (g_painel_unico) {
        /* Uma coluna, de cima para baixo, sem centrar: cartao que muda de lugar
         * a cada limite que aparece ou some faz a tela pular a toa.
         *
         * Os cartoes ENCHEM a coluna (critica de layout, 2026-12-01): com tres
         * limites sobravam ~140px vazios embaixo. A altura so muda quando a
         * quantidade muda, ate 140px — mais que isso, com o texto no tamanho
         * de sempre, o cartao fica oco; com quatro, o respiro cai para 10 e a
         * linha de frescor sai para eles caberem. */
        const bool apertado = quantos >= 4;
        const int gap = apertado ? 10 : 12;
        const int32_t util = g_painel_a - 16 - (apertado ? 16 : 44);
        int32_t h = (util - (quantos - 1) * gap) / quantos;
        if (h > 140) h = 140;
        for (int i = 0; i < g_qtd_cards; i++) {
            encaixar_cartao(i, h);
            lv_obj_align(g_card[i], LV_ALIGN_TOP_LEFT, CARD_X, 16 + i * (h + gap));
        }
        if (g_frescor) {
            if (apertado) lv_obj_add_flag(g_frescor, LV_OBJ_FLAG_HIDDEN);
            else          lv_obj_remove_flag(g_frescor, LV_OBJ_FLAG_HIDDEN);
        }
        return;
    }
    if (quantos > MAX_BARRAS) quantos = MAX_BARRAS;

    const bool apertado = (quantos >= MAX_BARRAS);
    const int gap = apertado ? CARD_GAP_MIN : CARD_GAP;
    const int y1  = apertado ? PAINEL_Y1_CHEIO : PAINEL_Y1;

    if (g_frescor) {
        if (apertado) lv_obj_add_flag(g_frescor, LV_OBJ_FLAG_HIDDEN);
        else          lv_obj_remove_flag(g_frescor, LV_OBJ_FLAG_HIDDEN);
    }

    const int alt = quantos * CARD_A + (quantos - 1) * gap;
    int y = PAINEL_Y0 + ((y1 - PAINEL_Y0) - alt) / 2;
    if (y < PAINEL_Y0) y = PAINEL_Y0;
    for (int i = 0; i < MAX_BARRAS; i++) {
        lv_obj_align(g_card[i], LV_ALIGN_TOP_LEFT, CARD_X, y + i * (CARD_A + gap));
    }
}

/* Estica o veu por `pct` da trilha e encosta a marca na ponta dele.
 *
 * Esconde os dois quando nao ha marca (-1, que o bridge manda para janela
 * expirada ou sem tamanho conhecido) e quando a marca nao chega a um tique de
 * largura — ali o "veu" seria so o tique sentado na ponta arredondada da barra.
 *
 * A marca comeca um tique ANTES da borda do veu, para o branco cair sobre o
 * veu e o preto imediatamente fora dele. Perto de 100% o preto sai da trilha e
 * o LVGL o recorta; o branco, que e o que marca a posicao, continua visivel. */
static void posicionar_ritmo(lv_obj_t *veu, lv_obj_t *marca, int pct)
{
    if (!veu || !marca) return;
    if (pct < 0 || pct > 100) {
        lv_obj_add_flag(veu, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(marca, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    const int trilha = g_card_l - 2 * CARD_PAD;
    const int l = (trilha * pct + 50) / 100;
    if (l < RITMO_TIQUE_L) {
        lv_obj_add_flag(veu, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_flag(marca, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    lv_obj_set_width(veu, l);
    lv_obj_set_pos(marca, l - RITMO_TIQUE_L, 0);
    lv_obj_remove_flag(veu, LV_OBJ_FLAG_HIDDEN);
    lv_obj_remove_flag(marca, LV_OBJ_FLAG_HIDDEN);
}

static void criar_painel(lv_obj_t *pai)
{
    lv_obj_t *titulo = lv_label_create(pai);
    g_titulo_limites = titulo;
    lv_label_set_text(titulo, "USAGE LIMITS");
    lv_obj_set_style_text_font(titulo, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(titulo, lv_color_make(150, 158, 172), 0);
    lv_obj_align(titulo, LV_ALIGN_TOP_MID, 0, 16);

    for (int i = 0; i < g_qtd_cards; i++) {
        /* O CARTAO.
         *
         * lv_obj_create nasce com fundo, borda e padding do tema, e com rolagem
         * propria — tudo zerado aqui. O so_decoracao e o que mantem o DESLIZE
         * funcionando: sem o EVENT_BUBBLE o cartao engole o arrasto e o
         * tileview nunca recebe o gesto, porque os cartoes cobrem justamente a
         * faixa da tela onde o dedo passa. */
        lv_obj_t *card = lv_obj_create(pai);
        lv_obj_set_size(card, g_card_l, CARD_A);
        lv_obj_set_style_bg_color(card, lv_color_make(24, 24, 30), 0);
        lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(card, 16, 0);
        lv_obj_set_style_border_width(card, 0, 0);
        lv_obj_set_style_pad_all(card, 0, 0);
        lv_obj_set_scrollbar_mode(card, LV_SCROLLBAR_MODE_OFF);
        so_decoracao(card);
        g_card[i] = card;

        /* Porcentagem: o maior elemento do cartao, no canto de leitura. */
        g_bar_pct[i] = lv_label_create(card);
        lv_obj_set_style_text_font(g_bar_pct[i], &lv_font_montserrat_32, 0);
        lv_obj_set_style_text_color(g_bar_pct[i], lv_color_make(238, 242, 248), 0);
        lv_obj_align(g_bar_pct[i], LV_ALIGN_TOP_LEFT, CARD_PAD, 4);
        lv_label_set_text(g_bar_pct[i], "");
        so_decoracao(g_bar_pct[i]);

        /* Nome do limite como PILULA: fundo no proprio label, com padding e
         * raio. Um container separado daria o mesmo desenho e um objeto a mais
         * por cartao — e objeto a mais aqui e area a mais para redesenhar. */
        g_bar_rotulo[i] = lv_label_create(card);
        lv_obj_set_style_text_font(g_bar_rotulo[i], &g_fonte_tag, 0);
        lv_obj_set_style_text_color(g_bar_rotulo[i], lv_color_make(228, 232, 240), 0);
        lv_obj_set_style_bg_color(g_bar_rotulo[i], lv_color_make(86, 78, 128), 0);
        lv_obj_set_style_bg_opa(g_bar_rotulo[i], LV_OPA_COVER, 0);
        lv_obj_set_style_radius(g_bar_rotulo[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_pad_hor(g_bar_rotulo[i], 12, 0);
        lv_obj_set_style_pad_ver(g_bar_rotulo[i], 5, 0);
        lv_obj_align(g_bar_rotulo[i], LV_ALIGN_TOP_RIGHT, -CARD_PAD, 14);
        lv_label_set_text(g_bar_rotulo[i], "");
        so_decoracao(g_bar_rotulo[i]);

        g_bar[i] = lv_bar_create(card);
        lv_obj_set_size(g_bar[i], g_card_l - 2 * CARD_PAD, BARRA_A);
        lv_obj_align(g_bar[i], LV_ALIGN_TOP_LEFT, CARD_PAD, 46);
        lv_bar_set_range(g_bar[i], 0, 100);
        /* Trilha CINZA, nao roxa: o realce de saturacao do P4 amplifica qualquer
         * cor e deixa os cinzas onde estao. Com a antiga (62,56,88), o veu de
         * ritmo virava uma faixa azul forte e 18% de uso parecia barra cheia.
         * Mesma luminancia da roxa, para o contraste com o cartao nao mudar. */
        lv_obj_set_style_bg_color(g_bar[i], lv_color_make(60, 60, 66), 0);
        lv_obj_set_style_radius(g_bar[i], BARRA_A / 2, 0);
        lv_obj_set_style_radius(g_bar[i], BARRA_A / 2, LV_PART_INDICATOR);
        so_decoracao(g_bar[i]);

        /* O VEU DE RITMO.
         *
         * Termina onde o preenchimento estaria se a janela tivesse sido gasta
         * em ritmo constante. Le-se um contra o outro: veu sobrando a direita
         * do preenchimento e folga, cor saturada sobrando a direita do veu e
         * excesso. Só um dos dois pode existir por vez.
         *
         * Deliberadamente neutro, e nao vermelho: o cor_do_pct ja gasta o
         * vermelho no preenchimento acima de 80%, e o ritmo medio e uma
         * referencia, nao um alerta.
         *
         * O clip_corner e obrigatorio — a barra tem raio BARRA_A/2, ou seja e
         * uma pilula, e sem ele os cantos quadrados do veu vazariam para fora
         * das pontas. Arredondar o veu seria pior: amaciaria justamente a borda
         * direita que carrega a leitura. */
        lv_obj_set_style_clip_corner(g_bar[i], true, LV_PART_MAIN);
        g_bar_ritmo[i] = lv_obj_create(g_bar[i]);
        lv_obj_set_pos(g_bar_ritmo[i], 0, 0);
        lv_obj_set_size(g_bar_ritmo[i], 0, LV_PCT(100));
        lv_obj_set_style_bg_color(g_bar_ritmo[i], lv_color_make(238, 242, 248), 0);
        lv_obj_set_style_bg_opa(g_bar_ritmo[i], LV_OPA_20, 0);
        lv_obj_set_style_radius(g_bar_ritmo[i], 0, 0);
        lv_obj_set_style_border_width(g_bar_ritmo[i], 0, 0);
        lv_obj_set_style_pad_all(g_bar_ritmo[i], 0, 0);
        lv_obj_add_flag(g_bar_ritmo[i], LV_OBJ_FLAG_HIDDEN);
        so_decoracao(g_bar_ritmo[i]);

        /* A MARCA: dois tiques da mesma largura e altura, branco e preto,
         * lado a lado na ponta do veu. A area do veu da a magnitude, a marca da
         * o ponto exato.
         *
         * O preto existe porque o branco sozinho DESAPARECE sobre os
         * preenchimentos claros que o cor_do_pct produz na faixa amarela. Duas
         * tintas opostas encostadas garantem que uma das duas contraste com o
         * que estiver embaixo, qualquer que seja.
         *
         * E um objeto preto de largura dupla com o branco alinhado a esquerda
         * dentro dele, e nao dois objetos posicionados: assim o par anda com
         * uma conta so, e o branco fica colado no preto por construcao.
         *
         * Irmao do veu e nao filho: o preto cai FORA da largura do veu, e o
         * LVGL recorta filho a area do pai (e o que o LV_OBJ_FLAG_OVERFLOW_VISIBLE
         * existe para desligar), entao dentro do veu ele nunca apareceria. */
        g_bar_marca[i] = lv_obj_create(g_bar[i]);
        lv_obj_set_size(g_bar_marca[i], 2 * RITMO_TIQUE_L, LV_PCT(100));
        lv_obj_set_style_bg_color(g_bar_marca[i], lv_color_make(0, 0, 0), 0);
        lv_obj_set_style_bg_opa(g_bar_marca[i], LV_OPA_COVER, 0);
        lv_obj_set_style_radius(g_bar_marca[i], 0, 0);
        lv_obj_set_style_border_width(g_bar_marca[i], 0, 0);
        lv_obj_set_style_pad_all(g_bar_marca[i], 0, 0);
        lv_obj_add_flag(g_bar_marca[i], LV_OBJ_FLAG_HIDDEN);
        so_decoracao(g_bar_marca[i]);

        lv_obj_t *tique = lv_obj_create(g_bar_marca[i]);
        lv_obj_set_size(tique, RITMO_TIQUE_L, LV_PCT(100));
        lv_obj_align(tique, LV_ALIGN_LEFT_MID, 0, 0);
        lv_obj_set_style_bg_color(tique, lv_color_make(238, 242, 248), 0);
        lv_obj_set_style_bg_opa(tique, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(tique, 0, 0);
        lv_obj_set_style_border_width(tique, 0, 0);
        so_decoracao(tique);

        g_bar_reset[i] = lv_label_create(card);
        lv_obj_set_style_text_font(g_bar_reset[i], &lv_font_montserrat_20, 0);
        lv_obj_set_style_text_color(g_bar_reset[i], lv_color_make(140, 150, 164), 0);
        lv_obj_align(g_bar_reset[i], LV_ALIGN_TOP_LEFT, CARD_PAD, 66);
        lv_label_set_text(g_bar_reset[i], "");
        so_decoracao(g_bar_reset[i]);
    }
    /* Antes do posicionar_cards, que decide se ele aparece. */
    g_frescor = lv_label_create(pai);
    lv_obj_set_style_text_font(g_frescor, &lv_font_montserrat_16, 0);
    lv_obj_set_style_text_color(g_frescor, lv_color_make(120, 128, 140), 0);
    lv_obj_align(g_frescor, LV_ALIGN_BOTTOM_MID, 0, -14);
    lv_label_set_text(g_frescor, "");

    posicionar_cards(g_qtd_cards);
}

/* Retangulo sem gesto nem rolagem. Com `fundo`, o mesmo cinza e raio dos
 * cartoes de limite; sem, so um quadro transparente para posicionar filhos. */
static lv_obj_t *caixa(lv_obj_t *pai, int32_t x, int32_t y, int32_t w, int32_t h, bool fundo)
{
    lv_obj_t *o = lv_obj_create(pai);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, lv_color_make(24, 24, 30), 0);
    lv_obj_set_style_bg_opa(o, fundo ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(o, fundo ? 16 : 0, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    lv_obj_set_scrollbar_mode(o, LV_SCROLLBAR_MODE_OFF);
    so_decoracao(o);
    return o;
}

/* O PAINEL UNICO: o que as telas de 480 mostram em duas paginas, de uma vez,
 * mais o que so cabe aqui.
 *
 *              paisagem (1280x720)
 *   +-------------+--------------+--------------+
 *   |   mascote   |   limites    |   relogio    |
 *   |     480     |  (1 coluna)  |   tempo      |
 *   |             |   24h        |   agenda     |
 *   |             |   frescor    |   macros     |
 *   +-------------+--------------+--------------+
 *   |  [capa]  musica / artista   [<<] [>||] [>>] |  <- ou o pedido de permissao
 *   +---------------------------------------------+
 *
 * No retrato (720x1280) e o mesmo, empilhado: mascote, faixa, e as duas colunas
 * lado a lado embaixo.
 *
 * O mascote mora num quadro de 480x480 — o MESMO tamanho da tela das AMOLED.
 * Assim tudo que o layout dele ja posiciona (vaga_de, a lista de sessoes, a
 * bateria, as interrogacoes) vale sem mudar uma linha, e as placas pequenas
 * continuam exatamente como eram.
 *
 * A faixa de baixo e do Spotify, deitado na largura toda — pedido em uso: capa
 * e controles lado a lado, botoes grandes. Quando o Claude pede permissao, o
 * pedido toma a faixa inteira com Aprovar/Negar e a devolve ao Spotify quando
 * respondido: o urgente ganha o lugar maior, pelo tempo em que e urgente.
 *
 * Devolve o quadro do mascote, que faz o papel do tile 0. */
static lv_obj_t *criar_painel_unico(lv_obj_t *raiz, int32_t W, int32_t H)
{
    lv_obj_t *tela;
    int32_t lim_x, lim_y, lim_w, lim_h, ad_x, ad_y;
    g_faixa_w = W;
    g_faixa_h = FAIXA_A;
    if (W >= H) {
        /* O que a faixa nao usa fica em cima: o quadro do mascote centra nos
         * 544, e as duas colunas ganham altura para quatro limites. */
        const int32_t topo = H - FAIXA_A;
        tela = caixa(raiz, 0, (topo - 480) / 2, 480, 480, false);
        g_faixa = caixa(raiz, 0, topo, g_faixa_w, g_faixa_h, false);
        lim_x = 480; lim_y = 0; lim_w = (W - 480) / 2; lim_h = topo;
        ad_x = lim_x + lim_w; ad_y = 0;
    } else {
        tela = caixa(raiz, (W - 480) / 2, 0, 480, 480, false);
        g_faixa = caixa(raiz, 0, 480, g_faixa_w, g_faixa_h, false);
        lim_x = 0; lim_y = 480 + g_faixa_h; lim_w = W / 2; lim_h = H - lim_y;
        ad_x = lim_w; ad_y = lim_y;
    }
    g_col_addons_w = W - ad_x;
    g_col_addons_h = lim_h;
    g_tile_painel = caixa(raiz, lim_x, lim_y, lim_w, lim_h, false);
    g_col_addons = caixa(raiz, ad_x, ad_y, g_col_addons_w, g_col_addons_h, false);

    /* Ate quatro cartoes de limite numa coluna; com quatro, a linha de frescor
     * sai (posicionar_cards). */
    g_painel_a = lim_h;
    g_card_l = lim_w - 2 * CARD_X;
    g_qtd_cards = MAX_BARRAS;
    criar_painel(g_tile_painel);
    /* Sem o titulo "USAGE LIMITS": os selos ja dizem o que e cada barra, e
     * nenhuma outra area desta tela tem titulo. O frescor vai a 20px: 16 nao
     * se le da cadeira. */
    lv_obj_add_flag(g_titulo_limites, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_text_font(g_frescor, &lv_font_montserrat_20, 0);
    return tela;
}

/* ————————————————————————————————————————————————
 *  Painel unico: coluna de addons e faixa de baixo
 * ———————————————————————————————————————————————— */

/* Os addons. A ordem que vale e a do bridge (board_addons no
 * ~/.wisp/config.json); a daqui e so a de fabrica. Altura fixa por cartao:
 * cartao que muda de tamanho conforme o conteudo faz a coluna inteira pular.
 *
 * O Spotify nao empilha na coluna — mora na faixa de baixo. Na lista ele so
 * diz se a faixa aparece. */
enum { AD_CLOCK, AD_WEATHER, AD_SPOTIFY, AD_CALENDAR, AD_QTD };
static const char *const AD_NOME[AD_QTD] = {"clock", "weather", "spotify", "calendar"};
static const int16_t AD_ALT[AD_QTD] = {64, 104, 0, 136};
static lv_obj_t *g_ad[AD_QTD];   /* g_ad[AD_SPOTIFY] e o cartao da faixa */
static bool g_sp_ligado = true;
static char g_ad_ordem[WISP_MAX_ADDONS * 10 + 1] = "-";   /* nada aplicado ainda */

#define CAPA_LADO WISP_COVER_SIZE
static lv_obj_t *g_sp_capa, *g_sp_titulo, *g_sp_artista, *g_sp_barra, *g_sp_play_l;
static lv_obj_t *g_sp_t0, *g_sp_t1;   /* tempo decorrido e duracao, nas pontas da barra */
static lv_image_dsc_t g_sp_capa_dsc[2];
static int g_sp_capa_i;
static lv_obj_t *g_cal_l1, *g_cal_l2, *g_cal_l3;   /* titulo, horario, quando */

static lv_obj_t *g_perm, *g_perm_tool, *g_perm_what, *g_perm_sim, *g_perm_nao;
static char g_perm_id[16];
static lv_obj_t *g_macro[WISP_MAX_MACROS], *g_macro_l[WISP_MAX_MACROS];
static lv_obj_t *g_macro_ic[WISP_MAX_MACROS];        /* onde o icone e desenhado */
static char g_macro_ic_nome[WISP_MAX_MACROS][10];    /* qual icone esta desenhado */
static int  g_macro_ic_estado[WISP_MAX_MACROS];      /* tinta com que foi desenhado; -1 = nada */

/* Quem precisa de voce agora (WISP_WAITING ou WISP_ASKING), ou -1. O ui_update
 * decide; a linha de estado e o >_ se pintam com a luz do rosto do mascote. */
static int g_chamado = -1;
static lv_color_t luz(int e) { return lv_color_make(COR[e].r, COR[e].g, COR[e].b); }
static int g_macros_postas = -1;
static ui_action_cb_t g_acao;

#define C_TEXTO     lv_color_make(230, 233, 238)
#define C_APAGADO   lv_color_make(120, 128, 140)
#define C_OK        lv_color_make(95, 207, 142)
#define C_FALHA     lv_color_make(226, 74, 62)
#define C_ESPERA    lv_color_make(232, 193, 90)
#define C_AZUL      lv_color_make(120, 170, 230)
#define C_BOTAO     lv_color_make(40, 40, 50)
#define C_TINTA     lv_color_make(20, 24, 28)
/* O roxo de sistema do macOS no modo escuro (#BF5AF2): a xicara do caffeinate
 * ligado fica dessa cor, como o simbolo ligado na barra do Mac. */
#define C_ROXO      lv_color_make(191, 90, 242)

/* Mexer em texto, cor e visibilidade SO quando mudam. ui_update_extras roda a
 * cada consulta ao bridge (600ms); reescrever o mesmo texto ou a mesma cor
 * invalida a area do mesmo jeito, e a tela passaria o dia se redesenhando. */
static void texto_se_mudou(lv_obj_t *l, const char *s)
{
    if (strcmp(lv_label_get_text(l), s) != 0) lv_label_set_text(l, s);
}

static void cor_se_mudou(lv_obj_t *o, lv_color_t c, bool fundo)
{
    lv_color_t atual = fundo ? lv_obj_get_style_bg_color(o, LV_PART_MAIN)
                             : lv_obj_get_style_text_color(o, LV_PART_MAIN);
    if (lv_color_eq(atual, c)) return;
    if (fundo) lv_obj_set_style_bg_color(o, c, 0);
    else       lv_obj_set_style_text_color(o, c, 0);
}

static void mostrar(lv_obj_t *o, bool sim)
{
    if (lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) != sim) return;
    if (sim) lv_obj_remove_flag(o, LV_OBJ_FLAG_HIDDEN);
    else     lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

static lv_obj_t *rotulo(lv_obj_t *pai, const lv_font_t *f, lv_color_t cor,
                        int32_t x, int32_t y, int32_t w)
{
    lv_obj_t *l = lv_label_create(pai);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, cor, 0);
    lv_label_set_text(l, "");
    if (w > 0) {
        lv_obj_set_width(l, w);
        lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    }
    lv_obj_set_pos(l, x, y);
    so_decoracao(l);
    return l;
}

/* O toque vira JSON para o POST /act, entregue a quem o main.c registrou — que
 * so enfileira: rede aqui, dentro da task do LVGL, travaria a tela.
 *
 * O log diz ONDE o dedo caiu. E assim que se confere a tabela de rotacao do
 * touch (toque_acompanha, no main.c) sem ver a tela: toca-se num botao e o log
 * tem de nomear aquele botao. */
static void acionar(const char *json)
{
    lv_point_t p = {0};
    lv_indev_t *in = lv_indev_active();
    if (in) lv_indev_get_point(in, &p);
    ESP_LOGI(TAG, "toque em %ld,%ld -> %s", (long) p.x, (long) p.y, json);
    if (g_acao) g_acao(json);
}

/* O pedido de permissao nasce onde estavam os botoes do Spotify: o Approve cobre
 * o Play e quase todo o Next. Um toque que ja ia pular de musica no instante em
 * que o pedido chega aprovaria um comando que ninguem leu. Por isso os dois
 * botoes nascem desabilitados e so acordam depois de PERM_TRAVA_MS. */
#define PERM_TRAVA_MS 800
static uint32_t g_perm_desde;

static void destravar_perm(lv_timer_t *t)
{
    (void) t;
    /* Um pedido mais novo tem o seu proprio timer: este nao o destrava antes. */
    if (!g_perm_id[0] || lv_tick_elaps(g_perm_desde) < PERM_TRAVA_MS) return;
    lv_obj_remove_state(g_perm_sim, LV_STATE_DISABLED);
    lv_obj_remove_state(g_perm_nao, LV_STATE_DISABLED);
}

static void tocar_perm(lv_event_t *e)
{
    if (!g_perm_id[0] || lv_tick_elaps(g_perm_desde) < PERM_TRAVA_MS) return;
    char j[64];
    snprintf(j, sizeof(j), "{\"a\":\"perm\",\"id\":\"%s\",\"ok\":%s}", g_perm_id,
             lv_event_get_user_data(e) ? "true" : "false");
    acionar(j);
    /* Um toque so. Os dois botoes se apagam ate o bridge mandar outro pedido:
     * sem isso, um segundo toque no outro botao pareceria ter valido. */
    lv_obj_add_state(g_perm_sim, LV_STATE_DISABLED);
    lv_obj_add_state(g_perm_nao, LV_STATE_DISABLED);
    /* E diz na hora o que foi decidido: o cartao so some na proxima consulta,
     * e sem isso o primeiro toque parecia nao ter valido. */
    const bool ok = lv_event_get_user_data(e) != NULL;
    lv_label_set_text(g_perm_tool, ok ? "Approved" : "Denied");
    lv_obj_set_style_text_color(g_perm_tool, ok ? C_OK : C_FALHA, 0);
}

static void tocar_sp(lv_event_t *e)
{
    char j[40];
    snprintf(j, sizeof(j), "{\"a\":\"sp\",\"c\":\"%s\"}", (const char *) lv_event_get_user_data(e));
    acionar(j);
}

static void tocar_macro(lv_event_t *e)
{
    char j[32];
    snprintf(j, sizeof(j), "{\"a\":\"mc\",\"i\":%d}", (int) (intptr_t) lv_event_get_user_data(e));
    acionar(j);
}

/* Botao de verdade — os unicos objetos CLICAVEIS desta tela, ao contrario de
 * tudo que passa por so_decoracao. Escurece ao ser pressionado e quase some
 * desabilitado: o toque tem de dar sinal na hora, nao na proxima consulta. */
static lv_obj_t *botao(lv_obj_t *pai, int32_t x, int32_t y, int32_t w, int32_t h,
                       lv_color_t fundo, lv_color_t tinta, const char *txt, const lv_font_t *f,
                       lv_event_cb_t cb, void *dado, lv_obj_t **rot)
{
    lv_obj_t *b = lv_button_create(pai);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_bg_color(b, fundo, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_border_width(b, 0, 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_60, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(b, LV_OPA_20, LV_STATE_DISABLED);
    lv_obj_t *l = lv_label_create(b);
    lv_label_set_text(l, txt);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, tinta, 0);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, dado);
    if (rot) *rot = l;
    return b;
}

/* A faixa de baixo: o Spotify e o pedido de permissao, no MESMO lugar, nunca
 * juntos. Os dois cartoes ocupam a faixa inteira. */
static void criar_faixa(void)
{
    const int32_t cw = g_faixa_w - 2 * CARD_X, ch = g_faixa_h - 16;
    const bool largo = cw >= 1000;   /* paisagem; no retrato tudo encolhe */

    /* —— Spotify: [capa] nome, artista, progresso ... [<<] [>||] [>>] —— */
    lv_obj_t *sp = caixa(g_faixa, CARD_X, 8, cw, ch, true);
    g_ad[AD_SPOTIFY] = sp;
    const int32_t cy = (ch - CAPA_LADO) / 2;
    lv_obj_t *moldura = caixa(sp, 16, cy, CAPA_LADO, CAPA_LADO, true);
    lv_obj_set_style_bg_color(moldura, C_BOTAO, 0);
    lv_obj_set_style_radius(moldura, 8, 0);
    g_sp_capa = lv_image_create(sp);
    lv_obj_set_pos(g_sp_capa, 16, cy);
    lv_obj_set_size(g_sp_capa, CAPA_LADO, CAPA_LADO);
    so_decoracao(g_sp_capa);
    lv_obj_add_flag(g_sp_capa, LV_OBJ_FLAG_HIDDEN);

    const int32_t bs = largo ? 88 : 64, gap = 16;
    const int32_t bx = cw - 16 - 3 * bs - 2 * gap, by = (ch - bs) / 2;
    static const char *const CMD[3] = {"prev", "playpause", "next"};
    static const char *const SIMB[3] = {LV_SYMBOL_PREV, LV_SYMBOL_PLAY, LV_SYMBOL_NEXT};
    for (int i = 0; i < 3; i++)
        botao(sp, bx + i * (bs + gap), by, bs, bs, C_BOTAO, C_TEXTO, SIMB[i],
              largo ? &lv_font_montserrat_32 : &lv_font_montserrat_24, tocar_sp,
              (void *) CMD[i], i == 1 ? &g_sp_play_l : NULL);

    /* Texto ao lado da capa, na altura dela: nome em cima, progresso e tempos
     * rentes ao pe. */
    const int32_t tx = 16 + CAPA_LADO + 24, tw = bx - 28 - tx;
    g_sp_titulo = rotulo(sp, largo ? &lv_font_montserrat_24 : &lv_font_montserrat_20, C_TEXTO,
                         tx, cy + 4, tw);
    g_sp_artista = rotulo(sp, largo ? &lv_font_montserrat_20 : &lv_font_montserrat_16, C_APAGADO,
                          tx, cy + 38, tw);
    g_sp_barra = lv_bar_create(sp);
    lv_obj_set_pos(g_sp_barra, tx, cy + CAPA_LADO - 30);
    lv_obj_set_size(g_sp_barra, tw, 8);
    lv_bar_set_range(g_sp_barra, 0, 1000);
    /* Trilha visivel: a antiga (50,50,62) dava 1,4:1 contra o cartao e sumia,
     * deixando a duracao solta no canto. Esta da ~2,6:1. */
    lv_obj_set_style_bg_color(g_sp_barra, lv_color_make(88, 90, 102), 0);
    lv_obj_set_style_bg_color(g_sp_barra, C_OK, LV_PART_INDICATOR);
    so_decoracao(g_sp_barra);
    /* Os dois tempos na mesma caixa da largura da barra, um alinhado a cada
     * ponta: ficam presos as extremidades dela sem conta de largura de texto. */
    const lv_font_t *ft = largo ? &lv_font_montserrat_20 : &lv_font_montserrat_16;
    const int32_t ty = cy + CAPA_LADO - (largo ? 20 : 16);
    g_sp_t0 = rotulo(sp, ft, C_APAGADO, tx, ty, tw);
    g_sp_t1 = rotulo(sp, ft, C_APAGADO, tx, ty, tw);
    lv_obj_set_style_text_align(g_sp_t1, LV_TEXT_ALIGN_RIGHT, 0);

    /* —— Pedido de permissao: o que se pede, e dois botoes grandes —— */
    g_perm = caixa(g_faixa, CARD_X, 8, cw, ch, true);
    lv_obj_set_style_border_width(g_perm, 2, 0);
    lv_obj_set_style_border_color(g_perm, C_ESPERA, 0);
    const int32_t pw = largo ? 200 : 140, ph = largo ? 88 : 72;
    /* 40px entre Negar e Aprovar: 16 (1,4mm) era pouco para duas escolhas
     * opostas. */
    const int32_t pgap = largo ? 40 : gap;
    const int32_t px = cw - 24 - 2 * pw - pgap, py = (ch - ph) / 2;
    g_perm_nao = botao(g_perm, px, py, pw, ph, C_FALHA, C_TINTA, "Deny",
                       largo ? &lv_font_montserrat_28 : &lv_font_montserrat_24,
                       tocar_perm, (void *) 0, NULL);
    g_perm_sim = botao(g_perm, px + pw + pgap, py, pw, ph, C_OK, C_TINTA, "Approve",
                       largo ? &lv_font_montserrat_28 : &lv_font_montserrat_24,
                       tocar_perm, (void *) 1, NULL);
    g_perm_tool = rotulo(g_perm, &lv_font_montserrat_24, C_ESPERA, 24, 18, px - 48);
    g_perm_what = rotulo(g_perm, &lv_font_montserrat_20, C_TEXTO, 24, 56, px - 48);
    lv_obj_set_height(g_perm_what, 72);   /* ate tres linhas, com reticencias */
    lv_obj_add_flag(g_perm, LV_OBJ_FLAG_HIDDEN);
}

/* Botoes de macro: icones, pequenos, numa linha no pe da coluna de addons
 * (pedido em uso: icone em vez de texto, e menores). Ficam sempre a mao — o
 * pedido de permissao nao os cobre. */
#define MACRO_A 88   /* era 52, depois 72: agora 7,6mm de alvo, a altura dos botoes do Spotify */
static void criar_macros(void)
{
    for (int i = 0; i < WISP_MAX_MACROS; i++) {
        g_macro[i] = botao(g_col_addons, CARD_X, 0, 80, MACRO_A, C_BOTAO, C_TEXTO, "",
                           &lv_font_montserrat_20, tocar_macro, (void *) (intptr_t) i, &g_macro_l[i]);
        /* A tela do icone desenhado, centrada no botao. Vazia ate o bridge
         * dizer qual macro mora neste botao. */
        g_macro_ic[i] = lv_obj_create(g_macro[i]);
        lv_obj_set_size(g_macro_ic[i], 48, 48);
        lv_obj_set_style_bg_opa(g_macro_ic[i], LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(g_macro_ic[i], 0, 0);
        lv_obj_set_style_pad_all(g_macro_ic[i], 0, 0);
        so_decoracao(g_macro_ic[i]);
        lv_obj_center(g_macro_ic[i]);
        lv_obj_add_flag(g_macro[i], LV_OBJ_FLAG_HIDDEN);
    }
}

/* A linha inteira se divide entre os botoes que existem: com tres, cada um
 * fica com um terco da coluna, em vez de um quarto fixo e um buraco no fim. */
static void posicionar_macros(int n)
{
    const int32_t w = g_col_addons_w - 2 * CARD_X;
    const int32_t bw = n > 0 ? (w - (n - 1) * 12) / n : w;
    for (int i = 0; i < n && i < WISP_MAX_MACROS; i++) {
        lv_obj_set_size(g_macro[i], bw, MACRO_A);
        lv_obj_set_pos(g_macro[i], CARD_X + i * (bw + 12), g_col_addons_h - 16 - MACRO_A);
    }
    g_macros_postas = n;
}

/* Os icones das macros embutidas, desenhados por primitivas como os do tempo.
 *
 * A primeira versao usava os simbolos da Montserrat do LVGL, que nao tem
 * cadeado nem xicara: sobraram olho fechado e olho aberto, e ninguem adivinhou
 * que eram "travar" e "manter acordado" (pergunta literal, em uso: "o que sao os
 * icones de olho?"). Cadeado e xicara de cafe sao os que se le sem legenda — a
 * xicara e o simbolo de sempre do caffeinate.
 *
 * Tudo aqui passa por so_decoracao: o arco do LVGL nasce CLICAVEL e roubaria o
 * toque do botao em que esta desenhado. */
static bool icone_desenhavel(const char *nome)
{
    return !strcmp(nome, "terminal") || !strcmp(nome, "lock") || !strcmp(nome, "awake");
}

static lv_obj_t *peca(lv_obj_t *pai, int32_t w, int32_t h, int32_t raio, lv_color_t cor,
                      int32_t x, int32_t y)
{
    lv_obj_t *o = lv_obj_create(pai);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, raio, 0);
    lv_obj_set_style_bg_color(o, cor, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(o, 0, 0);
    lv_obj_set_style_pad_all(o, 0, 0);
    so_decoracao(o);
    lv_obj_align(o, LV_ALIGN_CENTER, x, y);
    return o;
}

static lv_obj_t *meio_arco(lv_obj_t *pai, int32_t d, int32_t larg, int16_t a0, int16_t a1,
                           lv_color_t cor, int32_t x, int32_t y)
{
    lv_obj_t *a = lv_arc_create(pai);
    lv_obj_set_size(a, d, d);
    lv_arc_set_bg_angles(a, a0, a1);   /* 0 grau = 3 horas, sentido horario */
    lv_obj_remove_style(a, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_width(a, 0, LV_PART_INDICATOR);
    lv_obj_set_style_arc_width(a, larg, LV_PART_MAIN);
    lv_obj_set_style_arc_color(a, cor, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(a, true, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(a, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(a, 0, 0);
    so_decoracao(a);
    lv_obj_align(a, LV_ALIGN_CENTER, x, y);
    return a;
}

/* `ativo` so existe para quem tem estado (o Awake): ligado, a xicara fumega;
 * desligado, fica fria e apagada. O vapor e a diferenca que se ve de longe,
 * alem do verde do botao (pedido em uso: distinguir ativo de inativo). */
static void desenhar_icone_macro(lv_obj_t *c, const char *nome, lv_color_t cor, lv_color_t fundo,
                                 bool ativo)
{
    lv_obj_clean(c);
    if (!strcmp(nome, "terminal")) {
        lv_obj_t *l = lv_label_create(c);      /* o prompt: le-se "terminal" de longe */
        lv_label_set_text(l, ">_");
        lv_obj_set_style_text_font(l, &lv_font_montserrat_32, 0);
        lv_obj_set_style_text_color(l, cor, 0);
        so_decoracao(l);
        lv_obj_center(l);
    } else if (!strcmp(nome, "lock")) {
        meio_arco(c, 22, 5, 180, 360, cor, 0, -7);    /* alca */
        peca(c, 32, 22, 5, cor, 0, 9);                 /* corpo */
        peca(c, 6, 9, 3, fundo, 0, 9);                 /* buraco da chave */
    } else if (!strcmp(nome, "awake")) {
        peca(c, 24, 20, 6, cor, -4, 6);                /* xicara */
        meio_arco(c, 14, 4, 270, 90, cor, 9, 5);       /* asa */
        peca(c, 34, 4, 2, cor, -2, 19);                /* pires */
        if (ativo) {                                   /* vapor: so quando ligado */
            peca(c, 3, 9, 2, cor, -9, -12);
            peca(c, 3, 9, 2, cor, 0, -14);
        }
    }
}

/* O ui_update chama quando muda quem precisa de voce: o estado chega no payload
 * principal, e as macros so sao repintadas pelo ui_update_extras. Botao com
 * resultado de macro (rodando, ok, falha) manda na cor. */
static void repintar_terminal(void)
{
    for (int i = 0; i < g_macros_postas; i++) {
        if (strcmp(g_macro_ic_nome[i], "terminal") != 0 || g_macro_ic_estado[i] == 2) continue;
        const int estado = g_chamado >= 0 ? 4 + g_chamado : 0;
        if (g_macro_ic_estado[i] == estado) continue;
        g_macro_ic_estado[i] = estado;
        desenhar_icone_macro(g_macro_ic[i], "terminal", estado ? luz(g_chamado) : C_TEXTO,
                             C_BOTAO, false);
    }
}

/* Empilha os addons da coluna na ordem pedida. O que nao couber acima dos
 * botoes de macro fica de fora inteiro — cartao cortado e pior que ausente. */
static void posicionar_addons(const wisp_extras_t *x)
{
    int ordem[AD_QTD], n = 0;
    if (x && x->addon_count > 0) {
        for (int k = 0; k < x->addon_count && n < AD_QTD; k++)
            for (int a = 0; a < AD_QTD; a++)
                if (!strcmp(x->addons[k], AD_NOME[a])) { ordem[n++] = a; break; }
    } else {
        for (int a = 0; a < AD_QTD; a++) ordem[n++] = a;
    }
    g_sp_ligado = false;
    for (int a = 0; a < AD_QTD; a++)
        if (a != AD_SPOTIFY) mostrar(g_ad[a], false);
    const int32_t teto = g_col_addons_h - 16 - MACRO_A - 12;   /* acima da linha de macros */
    int32_t y = 16;
    for (int k = 0; k < n; k++) {
        const int a = ordem[k];
        if (a == AD_SPOTIFY) { g_sp_ligado = true; continue; }
        if (y + AD_ALT[a] > teto) break;
        lv_obj_set_y(g_ad[a], y);
        mostrar(g_ad[a], true);
        y += AD_ALT[a] + 12;
    }
    lv_obj_invalidate(g_col_addons);
}

/* Monta a coluna de addons, a faixa de baixo e a linha de 24h.
 *
 * Relogio e tempo sao os MESMOS objetos da tela de repouso: so mudam de pai, de
 * lugar e de tamanho, e o ui_update ja sabe preenche-los. Como ficam sempre
 * visiveis, o painel unico nao tem modo repouso — trocar o mascote pelo relogio
 * nao acrescentaria nada, so tiraria o mascote. */
static void criar_addons(void)
{
    const int32_t w = g_col_addons_w - 2 * CARD_X;
    for (int a = 0; a < AD_QTD; a++)
        if (a != AD_SPOTIFY) g_ad[a] = caixa(g_col_addons, CARD_X, 0, w, AD_ALT[a], true);

    /* Relogio numa linha: a hora a esquerda, a data a direita. */
    lv_obj_set_parent(g_hora, g_ad[AD_CLOCK]);
    lv_obj_align(g_hora, LV_ALIGN_LEFT_MID, 16, 0);
    lv_obj_set_parent(g_dia, g_ad[AD_CLOCK]);
    lv_obj_align(g_dia, LV_ALIGN_RIGHT_MID, -16, 2);

    /* Tempo compacto (pedido em uso: clima menor). O icone e desenhado por
     * primitivas para uma caixa de 150; aqui ele e encolhido inteiro pelo
     * transform da caixa, em vez de redesenhar cada icone em outro tamanho. A
     * temperatura perde a ampliacao que ganha na tela de repouso. */
    lv_obj_t *wx = g_ad[AD_WEATHER];
    lv_obj_set_parent(g_icone, wx);
    lv_obj_set_style_transform_pivot_x(g_icone, 75, 0);
    lv_obj_set_style_transform_pivot_y(g_icone, 75, 0);
    lv_obj_set_style_transform_scale(g_icone, 140, 0);    /* 256 = 100% */
    lv_obj_align(g_icone, LV_ALIGN_LEFT_MID, -27, 0);
    lv_obj_set_parent(g_temp, wx);
    lv_obj_set_style_transform_scale(g_temp, 256, 0);
    lv_obj_align(g_temp, LV_ALIGN_LEFT_MID, 96, -10);
    /* Branca, nao laranja: aqui o laranja e do Claude e do uso alto, e a
     * temperatura era o que mais chamava atencao na tela sendo o que menos pede
     * acao (critica de cor, 2026-12-01). Na tela de repouso das placas de 480,
     * sozinha, ela continua laranja. */
    lv_obj_set_style_text_color(g_temp, C_TEXTO, 0);
    lv_obj_set_parent(g_maxmin, wx);
    lv_obj_set_style_text_font(g_maxmin, &lv_font_montserrat_20, 0);
    lv_obj_align(g_maxmin, LV_ALIGN_LEFT_MID, 98, 30);
    lv_obj_set_parent(g_cond, wx);
    lv_obj_set_style_text_font(g_cond, &lv_font_montserrat_20, 0);
    lv_obj_set_width(g_cond, w - 220 - 12);
    lv_label_set_long_mode(g_cond, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_align(g_cond, LV_ALIGN_LEFT_MID, 220, -10);
    lv_obj_t *r[] = {g_hora, g_dia, g_icone, g_temp, g_cond, g_maxmin};
    for (size_t i = 0; i < sizeof(r) / sizeof(r[0]); i++)
        lv_obj_remove_flag(r[i], LV_OBJ_FLAG_HIDDEN);

    /* Agenda como o cartao de um evento no Google Agenda (pedido em uso): o
     * titulo em cima, o horario grande no meio e quando e embaixo. Contorno e
     * fundo seguem a urgencia — ver ui_update_extras. */
    g_cal_l1 = rotulo(g_ad[AD_CALENDAR], &lv_font_montserrat_24, C_TEXTO, 16, 14, w - 32);
    g_cal_l2 = rotulo(g_ad[AD_CALENDAR], &lv_font_montserrat_32, C_TEXTO, 16, 46, w - 32);
    g_cal_l3 = rotulo(g_ad[AD_CALENDAR], &lv_font_montserrat_20, C_APAGADO, 16, 96, w - 32);
    lv_obj_set_style_border_color(g_ad[AD_CALENDAR], C_AZUL, 0);
    lv_obj_set_style_border_width(g_ad[AD_CALENDAR], 0, 0);

    criar_faixa();
    criar_macros();
    posicionar_addons(NULL);   /* ordem de fabrica ate o bridge dizer outra */
}

bool ui_single_screen(void) { return g_painel_unico; }

void ui_on_action(ui_action_cb_t cb) { g_acao = cb; }

void ui_update_extras(const wisp_extras_t *x)
{
    if (!g_painel_unico || !x) return;
    char t[96], a[16], b[16];

    /* Uma linha no log quando o QUE chega muda — nao a cada consulta. Sem ver a
     * tela, e o que separa "o dado nao veio" de "veio e nao foi desenhado". */
    static int ult_assin = -1;
    const int assin = x->addon_count | x->has_spotify << 4 | x->has_calendar << 5 |
                      x->has_perm << 6 | x->macro_count << 8;
    if (assin != ult_assin) {
        ult_assin = assin;
        ESP_LOGI(TAG, "extras: %d addons, spotify %d, agenda %d, permissao %d, %d macros",
                 x->addon_count, x->has_spotify, x->has_calendar, x->has_perm, x->macro_count);
    }
    bsp_display_lock(-1);

    /* Ordem dos addons: reposiciona so quando o config.json mudou. */
    char ordem[sizeof(g_ad_ordem)] = "";
    for (int k = 0; k < x->addon_count; k++) {
        strncat(ordem, x->addons[k], sizeof(ordem) - strlen(ordem) - 1);
        strncat(ordem, ",", sizeof(ordem) - strlen(ordem) - 1);
    }
    if (strcmp(ordem, g_ad_ordem) != 0) {
        snprintf(g_ad_ordem, sizeof(g_ad_ordem), "%s", ordem);
        posicionar_addons(x);
    }

    /* Spotify */
    if (x->has_spotify) {
        texto_se_mudou(g_sp_titulo, x->sp_title);
        texto_se_mudou(g_sp_artista, x->sp_artist);
        texto_se_mudou(g_sp_play_l, x->sp_playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
        const int v = x->sp_dur > 0 ? x->sp_pos * 1000 / x->sp_dur : 0;
        if (lv_bar_get_value(g_sp_barra) != v) lv_bar_set_value(g_sp_barra, v, LV_ANIM_OFF);
        snprintf(a, sizeof(a), "%d:%02d", x->sp_pos / 60, x->sp_pos % 60);
        snprintf(b, sizeof(b), "%d:%02d", x->sp_dur / 60, x->sp_dur % 60);
        texto_se_mudou(g_sp_t0, a);
        texto_se_mudou(g_sp_t1, b);
    } else {
        texto_se_mudou(g_sp_titulo, "Spotify");
        texto_se_mudou(g_sp_artista, "nothing playing");
        texto_se_mudou(g_sp_play_l, LV_SYMBOL_PLAY);
        if (lv_bar_get_value(g_sp_barra) != 0) lv_bar_set_value(g_sp_barra, 0, LV_ANIM_OFF);
        texto_se_mudou(g_sp_t0, "");
        texto_se_mudou(g_sp_t1, "");
    }

    /* Agenda: perto da hora (5 min) ou em andamento, ambar — a cor de "olhe
     * para mim" desta tela. Sem acesso ou sem o app, o cartao DIZ isso: "no
     * meetings" ali afirmaria um dia livre que ninguem conseguiu ver. */
    /* A intensidade do cartao segue a urgencia (critica de cor, 2026-12-01):
     * amanha ou daqui a mais de 1h e um contorno discreto; dentro da hora,
     * azul; nos ultimos 5 min ou em andamento, ambar — o "precisa de voce" da
     * tela inteira. Antes a borda azul gritava igual para amanha e para ja. */
    lv_obj_t *cal = g_ad[AD_CALENDAR];
    int nivel = 0;                    /* 0 nada ou erro, 1 longe, 2 na hora, 3 agora */
    if (x->has_calendar && x->cal_err[0]) {
        const bool trancado = !strcmp(x->cal_err, "access"), google = !strcmp(x->cal_err, "google");
        texto_se_mudou(g_cal_l1, google ? "google calendar error"
                                 : trancado ? "calendar locked" : "calendar off");
        texto_se_mudou(g_cal_l3, google ? "check google_calendars in config"
                                 : trancado ? "allow Wisp: Privacy > Calendars"
                                            : "the Wisp app is not sending it");
        cor_se_mudou(g_cal_l1, google || trancado ? C_ESPERA : C_APAGADO, false);
    } else if (x->has_calendar) {
        nivel = x->cal_day[0] || x->cal_in > 60 ? 1 : x->cal_in > 5 ? 2 : 3;
        if (x->cal_day[0])       snprintf(t, sizeof(t), "%s", x->cal_day);    /* "tomorrow" */
        else if (x->cal_in <= 0) snprintf(t, sizeof(t), "%d min left", -x->cal_in);
        else if (x->cal_in < 60) snprintf(t, sizeof(t), "in %d min", x->cal_in);
        else                     snprintf(t, sizeof(t), "in %dh%02d", x->cal_in / 60, x->cal_in % 60);
        texto_se_mudou(g_cal_l1, x->cal_title);
        texto_se_mudou(g_cal_l2, !x->cal_day[0] && x->cal_in <= 0 ? "now" : x->cal_at);
        texto_se_mudou(g_cal_l3, t);
        cor_se_mudou(g_cal_l1, C_TEXTO, false);
        cor_se_mudou(g_cal_l2, nivel == 3 ? C_ESPERA : nivel == 2 ? C_AZUL : C_TEXTO, false);
    } else {
        texto_se_mudou(g_cal_l1, "no meetings");
        texto_se_mudou(g_cal_l3, "in the next 24 hours");
        cor_se_mudou(g_cal_l1, C_APAGADO, false);
    }
    /* Sem compromisso, a linha de baixo sobe para logo abaixo do titulo. */
    mostrar(g_cal_l2, nivel > 0);
    const int32_t y3 = nivel > 0 ? 96 : 50;
    if (lv_obj_get_y(g_cal_l3) != y3) lv_obj_set_y(g_cal_l3, y3);
    const int32_t borda = nivel == 0 ? 0 : nivel == 1 ? 1 : 2;
    const lv_color_t contorno = nivel == 3 ? C_ESPERA : nivel == 2 ? C_AZUL
                                                      : lv_color_make(64, 88, 124);
    if (lv_obj_get_style_border_width(cal, LV_PART_MAIN) != borda)
        lv_obj_set_style_border_width(cal, borda, 0);
    if (borda && !lv_color_eq(lv_obj_get_style_border_color(cal, LV_PART_MAIN), contorno))
        lv_obj_set_style_border_color(cal, contorno, 0);
    cor_se_mudou(cal, nivel == 3 ? lv_color_make(46, 38, 22)
                      : nivel == 2 ? lv_color_make(24, 32, 50) : lv_color_make(24, 24, 30), true);

    /* A faixa: o pedido de permissao manda; o Spotify fica para o resto. */
    if (x->has_perm) {
        if (strcmp(g_perm_id, x->perm_id) != 0) {
            /* Pedido NOVO: nasce travado, e destravar_perm rearma os botoes. */
            snprintf(g_perm_id, sizeof(g_perm_id), "%s", x->perm_id);
            lv_obj_add_state(g_perm_sim, LV_STATE_DISABLED);
            lv_obj_add_state(g_perm_nao, LV_STATE_DISABLED);
            g_perm_desde = lv_tick_get();
            lv_timer_set_repeat_count(lv_timer_create(destravar_perm, PERM_TRAVA_MS, NULL), 1);
            snprintf(t, sizeof(t), "%s  -  %s", x->perm_tool, x->perm_project);
            texto_se_mudou(g_perm_tool, t);
            cor_se_mudou(g_perm_tool, C_ESPERA, false);   /* o toque anterior a pintou */
            texto_se_mudou(g_perm_what, x->perm_what);
        }
        mostrar(g_ad[AD_SPOTIFY], false);
        mostrar(g_perm, true);
    } else {
        g_perm_id[0] = '\0';
        mostrar(g_perm, false);
        mostrar(g_ad[AD_SPOTIFY], g_sp_ligado);
    }

    /* Macros: sempre a mao, coloridas pelo resultado da ultima execucao. */
    const int nm = x->macro_count < WISP_MAX_MACROS ? x->macro_count : WISP_MAX_MACROS;
    if (nm != g_macros_postas) posicionar_macros(nm);
    for (int i = 0; i < WISP_MAX_MACROS; i++) {
        const bool tem = i < nm;
        mostrar(g_macro[i], tem);
        if (!tem) continue;
        /* Fundo pelo resultado das macros do config.json: rodando ambar, deu
         * certo verde, falhou vermelho. O Awake ligado ("on") NAO pinta o botao:
         * so o icone fica roxo, como o simbolo ligado na barra do Mac (pedido em
         * uso: "so o icone ativo, nao o box inteiro"). */
        const char *s = x->macro_status[i];
        const bool ligado = !strcmp(s, "on");
        const lv_color_t fundo = !strcmp(s, "run") ? C_ESPERA
                                 : !strcmp(s, "ok") ? C_OK
                                 : !strcmp(s, "fail") ? C_FALHA : C_BOTAO;
        /* Tinta: roxa no Awake ligado, apagada no Awake desligado (quem tem
         * estado mostra que esta parado), escura sobre ambar/verde/vermelho e
         * clara no resto. */
        const bool desligado = !s[0] && !strcmp(x->macro_icon[i], "awake");
        /* O >_ acende com a luz do rosto do mascote quando uma sessao precisa
         * de voce: tocar nele leva exatamente a aba dela no Orca. */
        const bool chamando = !s[0] && g_chamado >= 0 && !strcmp(x->macro_icon[i], "terminal");
        const int estado = ligado ? 1 : s[0] ? 2 : desligado ? 3 : chamando ? 4 + g_chamado : 0;
        const lv_color_t tinta = estado == 1 ? C_ROXO : estado == 2 ? C_TINTA
                                 : estado == 3 ? C_APAGADO : chamando ? luz(g_chamado) : C_TEXTO;
        cor_se_mudou(g_macro[i], fundo, true);
        if (icone_desenhavel(x->macro_icon[i])) {
            /* Redesenha so quando o icone ou a tinta mudam — nao a cada consulta. */
            if (strcmp(g_macro_ic_nome[i], x->macro_icon[i]) != 0 || g_macro_ic_estado[i] != estado) {
                snprintf(g_macro_ic_nome[i], sizeof(g_macro_ic_nome[i]), "%s", x->macro_icon[i]);
                g_macro_ic_estado[i] = estado;
                desenhar_icone_macro(g_macro_ic[i], x->macro_icon[i], tinta, fundo, ligado);
            }
            texto_se_mudou(g_macro_l[i], "");
            mostrar(g_macro_ic[i], true);
        } else {
            texto_se_mudou(g_macro_l[i], x->macro_label[i]);
            cor_se_mudou(g_macro_l[i], tinta, false);
            mostrar(g_macro_ic[i], false);
        }
    }
    bsp_display_unlock();
}

void ui_set_cover(const uint8_t *px, int w, int h)
{
    if (!g_painel_unico) return;
    bsp_display_lock(-1);
    if (px && w > 0 && h > 0) {
        /* Dois descritores alternados, em passo com os dois buffers do main.c:
         * o ponteiro da fonte muda a cada capa. E RGB565 cru, que o LVGL
         * desenha direto do buffer, sem copia em cache. */
        g_sp_capa_i ^= 1;
        lv_image_dsc_t *d = &g_sp_capa_dsc[g_sp_capa_i];
        memset(d, 0, sizeof(*d));
        d->header.magic = LV_IMAGE_HEADER_MAGIC;
        d->header.cf = LV_COLOR_FORMAT_RGB565;
        d->header.w = w;
        d->header.h = h;
        d->header.stride = w * 2;
        d->data = px;
        d->data_size = (uint32_t) w * h * 2;
        lv_image_set_src(g_sp_capa, d);
        mostrar(g_sp_capa, true);
        ESP_LOGI(TAG, "capa aplicada (%dx%d)", w, h);
    } else {
        mostrar(g_sp_capa, false);
    }
    bsp_display_unlock();
}

static void criar_mascote(lv_obj_t *pai, mascote_t *m)
{
    /* CARCACA: a caixa creme do computador. */
    m->corpo = lv_obj_create(pai);
    lv_obj_set_style_border_width(m->corpo, 0, 0);
    lv_obj_set_style_pad_all(m->corpo, 0, 0);
    lv_obj_set_style_bg_color(m->corpo, C_CARCACA_T, 0);
    lv_obj_set_style_bg_grad_color(m->corpo, C_CARCACA_B, 0);
    lv_obj_set_style_bg_grad_dir(m->corpo, LV_GRAD_DIR_VER, 0);
    so_decoracao(m->corpo);

    /* BRACOS: dois toquinhos nas laterais. Filhos da carcaca, entao somem
     * junto com ela sem precisar entrar em lista nenhuma. */
    for (int i = 0; i < 2; i++) {
        m->braco[i] = lv_obj_create(pai);
        lv_obj_set_style_border_width(m->braco[i], 0, 0);
        lv_obj_set_style_bg_color(m->braco[i], C_CARCACA_B, 0);
        lv_obj_set_style_pad_all(m->braco[i], 0, 0);
        so_decoracao(m->braco[i]);
    }

    /* MOLDURA: um retangulo escuro logo atras da tela, deslocado para baixo.
     * E o truque mais barato de profundidade que existe — o olho le a sombra
     * na borda de cima como "isto esta AFUNDADO na carcaca". Sem ela, tela e
     * carcaca parecem adesivos no mesmo plano. */
    m->moldura = lv_obj_create(m->corpo);
    lv_obj_set_style_border_width(m->moldura, 0, 0);
    lv_obj_set_style_bg_color(m->moldura, lv_color_make(150, 138, 118), 0);
    lv_obj_set_style_pad_all(m->moldura, 0, 0);
    so_decoracao(m->moldura);

    /* BRILHO DO TOPO: faixa clara na parte de cima da carcaca. Plastico
     * arredondado sob luz de cima tem essa banda; sem ela a caixa e um
     * retangulo pintado. */
    m->topo = lv_obj_create(m->corpo);
    lv_obj_set_style_border_width(m->topo, 0, 0);
    lv_obj_set_style_bg_color(m->topo, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(m->topo, LV_OPA_30, 0);
    lv_obj_set_style_bg_grad_color(m->topo, lv_color_white(), 0);
    lv_obj_set_style_bg_grad_dir(m->topo, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_main_opa(m->topo, LV_OPA_40, 0);
    lv_obj_set_style_bg_grad_opa(m->topo, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(m->topo, 0, 0);
    so_decoracao(m->topo);

    /* TELA: o rosto. E ela que recebe a cor do estado. */
    m->tela = lv_obj_create(m->corpo);
    lv_obj_set_style_border_width(m->tela, 0, 0);
    lv_obj_set_style_pad_all(m->tela, 0, 0);
    lv_obj_set_style_bg_grad_dir(m->tela, LV_GRAD_DIR_VER, 0);
    so_decoracao(m->tela);

    /* LUZ: nucleo claro no meio da tela, esmaecendo para baixo. Um CRT nao
     * ilumina por igual — o centro estoura e as bordas caem. E o que mais
     * faz a tela parecer ACESA em vez de pintada. */
    m->luz = lv_obj_create(m->tela);
    lv_obj_set_style_border_width(m->luz, 0, 0);
    lv_obj_set_style_bg_color(m->luz, lv_color_white(), 0);
    lv_obj_set_style_bg_grad_color(m->luz, lv_color_white(), 0);
    lv_obj_set_style_bg_grad_dir(m->luz, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_main_opa(m->luz, LV_OPA_40, 0);
    lv_obj_set_style_bg_grad_opa(m->luz, LV_OPA_TRANSP, 0);
    lv_obj_set_style_pad_all(m->luz, 0, 0);
    so_decoracao(m->luz);

    /* SCANLINES: duas faixas escuras finas. Sao elas que dizem "isto e uma
     * tela de varredura", nao um retangulo laranja. */
    for (int i = 0; i < 2; i++) {
        m->scan[i] = lv_obj_create(m->tela);
        lv_obj_set_style_border_width(m->scan[i], 0, 0);
        lv_obj_set_style_radius(m->scan[i], 0, 0);
        lv_obj_set_style_bg_color(m->scan[i], lv_color_black(), 0);
        lv_obj_set_style_bg_opa(m->scan[i], LV_OPA_10, 0);
        lv_obj_set_style_pad_all(m->scan[i], 0, 0);
        so_decoracao(m->scan[i]);
    }

    for (int i = 0; i < 2; i++) {
        /* BRANCO do olho. Antes o olho inteiro era escuro — duas frestas num
         * corpo redondo, que lia como focinho. Olho de verdade tem branco,
         * pupila e um ponto de brilho; sem o brilho ele vira buraco. */
        m->olho[i] = lv_obj_create(m->tela);
        /* Olho de PIXEL: quadrado com canto minimo. Numa tela CRT o
         * rosto e desenhado por blocos, nao por formas organicas. */
        lv_obj_set_style_radius(m->olho[i], 2, 0);
        lv_obj_set_style_border_width(m->olho[i], 0, 0);
        lv_obj_set_style_bg_color(m->olho[i], lv_color_make(74, 44, 18), 0);
        lv_obj_set_style_pad_all(m->olho[i], 0, 0);
        so_decoracao(m->olho[i]);

        m->pupila[i] = lv_obj_create(m->olho[i]);
        lv_obj_set_style_radius(m->pupila[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(m->pupila[i], 0, 0);
        lv_obj_set_style_bg_color(m->pupila[i], lv_color_make(26, 18, 24), 0);
        lv_obj_set_style_pad_all(m->pupila[i], 0, 0);
        so_decoracao(m->pupila[i]);

        m->brilho[i] = lv_obj_create(m->pupila[i]);
        lv_obj_set_style_radius(m->brilho[i], LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(m->brilho[i], 0, 0);
        lv_obj_set_style_bg_color(m->brilho[i], lv_color_white(), 0);
        lv_obj_set_style_pad_all(m->brilho[i], 0, 0);
        so_decoracao(m->brilho[i]);

        /* Sobrancelha como LINHA, nao como retangulo girado.
         *
         * A primeira versao usava transform_rotation, e isso custou caro: no
         * LVGL 9 qualquer objeto transformado e renderizado num buffer de
         * CAMADA temporario. Oito sobrancelhas = oito camadas disputando a
         * RAM interna, que aqui e o recurso mais escasso da placa. O
         * resultado foi `Failed to allocate priv TX buffer` e o desenho
         * falhando de vez — que na tela aparece como coisa sobre coisa,
         * porque o pixel velho nunca e coberto.
         *
         * Uma linha de dois pontos ja nasce inclinada. Zero camada. */
        m->sobrancelha[i] = lv_line_create(m->tela);
        lv_obj_set_style_line_color(m->sobrancelha[i], lv_color_make(40, 24, 22), 0);
        lv_obj_set_style_line_opa(m->sobrancelha[i], LV_OPA_80, 0);
        lv_obj_set_style_line_rounded(m->sobrancelha[i], true, 0);
        so_decoracao(m->sobrancelha[i]);
    }

    /* Boca: UM arco serve para todas as formas. Voltado para baixo vira
     * sorriso, para cima vira aflicao, fechado em 360 vira o "o" de surpresa.
     * Sete widgets diferentes dariam o mesmo resultado com sete vezes mais
     * objetos na tela — e objeto custa varredura. */
    m->boca = lv_arc_create(m->tela);
    lv_obj_remove_style(m->boca, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_width(m->boca, 0, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(m->boca, lv_color_make(40, 24, 22), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(m->boca, LV_OPA_80, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(m->boca, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(m->boca, 0, 0);
    so_decoracao(m->boca);
    m->p_boca = -1;

    /* Mascote de imagem. Fica ACIMA de tudo e, quando existe, o desenho
     * inteiro e escondido — nao ha meio-termo entre os dois. */
    if (s_tem_fotos) {
        m->foto = lv_image_create(pai);
        so_decoracao(m->foto);
    }

    /* A luz que paira acima da cabeca: um will-o-the-wisp, que e de onde vem o nome. */
    m->chama = lv_obj_create(pai);
    lv_obj_set_style_radius(m->chama, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(m->chama, 0, 0);
    lv_obj_set_style_bg_color(m->chama, lv_color_make(255, 214, 130), 0);
    lv_obj_set_style_bg_grad_color(m->chama, lv_color_make(250, 140, 50), 0);
    lv_obj_set_style_bg_grad_dir(m->chama, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_pad_all(m->chama, 0, 0);
    so_decoracao(m->chama);

    m->wisp = lv_obj_create(pai);
    lv_obj_set_size(m->wisp, 14, 14);
    lv_obj_set_style_radius(m->wisp, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_border_width(m->wisp, 0, 0);
    lv_obj_add_flag(m->wisp, LV_OBJ_FLAG_HIDDEN);
    so_decoracao(m->wisp);

    m->detail = lv_label_create(pai);
    lv_obj_set_style_text_color(m->detail, lv_color_make(230, 233, 238), 0);
    lv_label_set_text(m->detail, "");

    m->project = lv_label_create(pai);
    lv_obj_set_style_text_color(m->project, lv_color_make(134, 144, 158), 0);
    lv_label_set_text(m->project, "");

    /* Um unico objeto: fundo circular e glifo, por cima do canto da foto. */
    m->provider_badge = lv_label_create(pai);
    lv_obj_set_size(m->provider_badge, 72, 72);
    lv_obj_set_style_radius(m->provider_badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(m->provider_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_text_font(m->provider_badge, &wisp_provider_large_font, 0);
    lv_obj_set_style_text_color(m->provider_badge, lv_color_make(20, 24, 28), 0);
    lv_obj_set_style_text_align(m->provider_badge, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_pad_top(m->provider_badge, 18, 0);
    lv_label_set_text(m->provider_badge, "");
    so_decoracao(m->provider_badge);
    lv_obj_add_flag(m->provider_badge, LV_OBJ_FLAG_HIDDEN);

    m->alvo = WISP_OFFLINE;
    m->anterior = WISP_COUNT;
    m->olho_alt = 6;
    m->p_alt = -1;
    m->ang = -(float) M_PI / 2;
    m->d = 236;
}

void ui_create(void)
{
    /* Uma unica alocacao permite ao allocator usar PSRAM quando disponivel,
     * em vez de reservar este cache na escassa RAM interna estatica. */
    g_limites = heap_caps_calloc(2, sizeof(*g_limites), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!g_limites) g_limites = lv_malloc_zeroed(2 * sizeof(*g_limites));
    LV_ASSERT_MALLOC(g_limites);
    g_fonte_tag = lv_font_montserrat_16;
    g_fonte_tag.fallback = &wisp_provider_font;
    lv_obj_t *raiz = lv_screen_active();
    lv_obj_set_style_bg_color(raiz, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(raiz, LV_OPA_COVER, 0);
    lv_obj_remove_flag(raiz, LV_OBJ_FLAG_SCROLLABLE);

    /* QUAL layout, pelo tamanho da tela — nunca pelo chip.
     *
     * Cabe o quadro de 480 do mascote com as acoes embaixo e mais duas
     * colunas? Entao e o painel unico. Numa tela de 480 a resposta e nao, e
     * tudo segue como sempre foi: duas paginas num tileview. */
    const int32_t W = lv_display_get_horizontal_resolution(NULL);
    const int32_t H = lv_display_get_vertical_resolution(NULL);
    g_painel_unico = LV_MAX(W, H) >= PAINEL_MIN_LONGO && LV_MIN(W, H) >= PAINEL_MIN_CURTO;
    ESP_LOGI(TAG, "tela %ldx%ld: %s", (long) W, (long) H,
             g_painel_unico ? "painel unico" : "duas paginas");

    lv_obj_t *tela;
    if (g_painel_unico) {
        tela = criar_painel_unico(raiz, W, H);
    } else {
        lv_obj_t *tv = lv_tileview_create(raiz);
        lv_obj_set_size(tv, 480, 480);
        lv_obj_set_style_bg_color(tv, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(tv, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(tv, 0, 0);
        lv_obj_set_scrollbar_mode(tv, LV_SCROLLBAR_MODE_OFF);

        tela          = lv_tileview_add_tile(tv, 0, 0, LV_DIR_RIGHT);
        g_tile_painel = lv_tileview_add_tile(tv, 1, 0, LV_DIR_LEFT);
        g_tv = tv;
        g_telas[0] = tela;
        g_telas[1] = g_tile_painel;
        lv_obj_t *tiles[2] = {tela, g_tile_painel};
        for (int i = 0; i < 2; i++) {
            lv_obj_set_style_bg_color(tiles[i], lv_color_black(), 0);
            lv_obj_set_style_bg_opa(tiles[i], LV_OPA_COVER, 0);
            lv_obj_remove_flag(tiles[i], LV_OBJ_FLAG_SCROLLABLE);
        }
        criar_painel(g_tile_painel);
        for (lv_indev_t *indev = lv_indev_get_next(NULL); indev; indev = lv_indev_get_next(indev)) {
            if (lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
                lv_indev_add_event_cb(indev, gesto_limites, LV_EVENT_PRESSED, NULL);
                lv_indev_add_event_cb(indev, gesto_limites, LV_EVENT_RELEASED, NULL);
            }
        }
    }

    carregar_fotos();
    for (int i = 0; i < WISP_MAX_SESSIONS; i++) criar_mascote(tela, &g_m[i]);

    for (int i = 0; i < QTD_INTERROG; i++) {
        g_interrog[i] = lv_label_create(tela);
        lv_label_set_text(g_interrog[i], "?");
        lv_obj_set_style_text_font(g_interrog[i], &lv_font_montserrat_38, 0);
        lv_obj_add_flag(g_interrog[i], LV_OBJ_FLAG_HIDDEN);
    }

    /* —— bateria ——
     * Canto superior DIREITO. Os dois cantos de cima ficam livres nos tres
     * layouts — a grade de quatro mascotes para a 52px da borda e o relogio
     * comeca em y=84 — entao a escolha e de gosto, nao de espaco.
     *
     * Margem de 40px, nao 16: com 16 o raio de carregando encostava na borda
     * e sumia. O painel tem 480px de vidro mas nem todo ele se ve — a moldura
     * come a beirada, e mais ainda nos cantos, que sao arredondados. 40 e a
     * mesma folga com que a grade de mascotes para da borda (52px), e da o
     * mesmo respiro nos dois eixos para o canto redondo nao morder nada. */
    g_bateria = lv_label_create(tela);
    lv_obj_set_style_text_font(g_bateria, &lv_font_montserrat_20, 0);
    lv_label_set_text(g_bateria, "");
    lv_obj_align(g_bateria, LV_ALIGN_TOP_RIGHT, -40, 26);

    /* —— repouso —— */
    g_hora = lv_label_create(tela);
    lv_obj_set_style_text_font(g_hora, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(g_hora, lv_color_make(238, 242, 248), 0);
    lv_label_set_text(g_hora, "--:--");
    lv_obj_align(g_hora, LV_ALIGN_CENTER, 0, -156);

    g_dia = lv_label_create(tela);
    lv_obj_set_style_text_font(g_dia, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(g_dia, lv_color_make(140, 150, 164), 0);
    lv_label_set_text(g_dia, "");
    lv_obj_align(g_dia, LV_ALIGN_CENTER, 0, -108);

    g_icone = lv_obj_create(tela);
    lv_obj_set_size(g_icone, 150, 150);
    lv_obj_set_style_bg_opa(g_icone, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(g_icone, 0, 0);
    lv_obj_set_style_pad_all(g_icone, 0, 0);
    so_decoracao(g_icone);
    lv_obj_align(g_icone, LV_ALIGN_CENTER, 0, -6);

    g_temp = lv_label_create(tela);
    lv_obj_set_style_text_font(g_temp, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(g_temp, lv_color_make(232, 132, 90), 0);
    lv_label_set_text(g_temp, "");
    /* 48 é a MAIOR Montserrat embutida no LVGL. Para passar disso sem gerar
     * fonte customizada, escalamos o rótulo. Aqui o transform é barato: a
     * temperatura muda a cada 15 min, não a cada quadro. */
    lv_obj_set_style_transform_pivot_x(g_temp, lv_pct(50), 0);
    lv_obj_set_style_transform_pivot_y(g_temp, lv_pct(50), 0);
    lv_obj_set_style_transform_scale_x(g_temp, 333, 0);   /* 256 = 100% */
    lv_obj_set_style_transform_scale_y(g_temp, 333, 0);
    lv_obj_align(g_temp, LV_ALIGN_CENTER, 0, 100);

    g_cond = lv_label_create(tela);
    lv_obj_set_style_text_font(g_cond, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(g_cond, lv_color_make(184, 192, 204), 0);
    lv_label_set_text(g_cond, "");
    lv_obj_align(g_cond, LV_ALIGN_CENTER, 0, 148);

    g_maxmin = lv_label_create(tela);
    lv_obj_set_style_text_font(g_maxmin, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(g_maxmin, lv_color_make(122, 130, 142), 0);
    lv_label_set_text(g_maxmin, "");
    lv_obj_align(g_maxmin, LV_ALIGN_CENTER, 0, 188);

    lv_obj_t *r[] = {g_hora, g_dia, g_icone, g_temp, g_cond, g_maxmin};
    for (size_t i = 0; i < sizeof(r) / sizeof(r[0]); i++)
        lv_obj_add_flag(r[i], LV_OBJ_FLAG_HIDDEN);
    if (g_painel_unico) criar_addons();

    aplicar_layout(1);
    g_ultima_medida = lv_tick_get();
    lv_display_add_event_cb(lv_display_get_default(), ao_refrescar,
                            LV_EVENT_REFR_READY, NULL);
    lv_timer_create(animar, PERIODO_MS, NULL);
}

/* ————————————————————————————————————————————————
 *  Atualização
 * ———————————————————————————————————————————————— */
void ui_update(const wisp_data_t *d)
{
    if (!d) return;
    int n = d->session_count;
    if (n > WISP_MAX_SESSIONS) n = WISP_MAX_SESSIONS;

    /* Relogio so depois de repouso_s de silencio — nao assim que a lista de
     * sessoes esvazia.
     *
     * Este campo existia e NAO era usado: o bridge mandava `rest` desde
     * sempre, a placa parseava para d->rest_s, e a decisao aqui olhava
     * apenas "a lista esta vazia?". Como o bridge tira a sessao da lista
     * depois de 30s parada, o limiar de verdade era 30 segundos, e mexer em
     * REPOUSO_S do lado do bridge nao mudava nada na tela.
     *
     * No intervalo entre a sessao sair da lista e o repouso comecar, cai no
     * mascote ocioso generico logo abaixo — que e a leitura certa: nao ha
     * sessao ativa para nomear, mas tambem ainda nao e hora de desistir dela.
     *
     * idade_s < 0 = nenhuma sessao conhecida desde que o bridge subiu. Ai o
     * relogio entra direto: nao ha trabalho para esperar. */
    bool sem_sessao = (n == 0);
    bool ocioso_bastante = (d->age_s < 0 || d->age_s >= d->rest_s);
    /* No painel unico o relogio e o tempo estao sempre na coluna de addons
     * (criar_addons): o repouso so tiraria o mascote, sem mostrar nada novo. */
    bool repouso = !g_painel_unico && sem_sessao && d->clock[0] && d->rest_s > 0
                   && ocioso_bastante;

    /* UM mascote, sempre — mesmo com varias sessoes.
     *
     * Dividir a tela em dois ou quatro parecia obvio e nao funciona: a
     * imagem encolhe para caber na vaga e sai CORTADA, porque o PNG tem
     * proporcao propria e a vaga nao. E quatro bonecos espremidos sao
     * quatro caras identicas em miniatura — nenhuma legivel de longe, que
     * e a unica coisa que esta tela precisa fazer.
     *
     * A sessao mais urgente e quem aparece; a lista abaixo do rotulo nomeia
     * TODAS as que estao rodando. Mesma decisao do flutuante no Mac. */
    n = 1;

    bsp_display_lock(-1);

    /* Bateria: nao depende de modo, layout nem sessao — mas depende do MUTEX.
     *
     * Este bloco ja esteve no topo da funcao, antes do bsp_display_lock(), e
     * aquilo travava a placa. Mexer em objeto do LVGL fora do mutex corre com
     * a task de render: o watchdog pegou a task de rede presa dentro de
     * lv_inv_area(), andando numa lista de invalidacao corrompida. Na tela o
     * sintoma era enganoso — a placa conectava, reportava UMA vez e emudecia,
     * o que parece problema de rede e nao e.
     *
     * Sem medida o rotulo fica VAZIO em vez de "--%". Placa no cabo, sem
     * celula instalada, e uma configuracao legitima; anunciar ignorancia ali
     * seria ruido permanente para quem nunca vai usar bateria.
     *
     * A cor e o aviso. Cinza e o mesmo tom da data no relogio, ou seja,
     * informacao de fundo que nao compete com o mascote. Abaixo de 20% vira
     * o mesmo ambar da temperatura, que ja e a cor de "olhe para mim" nesta
     * tela — nao inventamos um vermelho novo so para isto. */
    if (d->battery_pct < 0) {
        lv_label_set_text(g_bateria, "");
    } else {
        bool baixa = d->battery_pct <= 20 && !d->battery_charging;
        lv_obj_set_style_text_color(g_bateria,
            baixa ? lv_color_make(232, 132, 90) : lv_color_make(140, 150, 164), 0);
        lv_label_set_text_fmt(g_bateria, "%d%%%s", d->battery_pct,
                              d->battery_charging ? " " LV_SYMBOL_CHARGE : "");
    }

    /* Toda troca de arranjo repinta a tela inteira.
     *
     * POR QUE, em uma linha: esconder objeto no LVGL não apaga pixel — apenas
     * marca a área como suja para que ALGUÉM redesenhe por cima. Rodamos em
     * modo PARCIAL (buffer de 16 linhas, imposto pela disputa de RAM com o
     * WiFi), e nesse modo uma invalidação perdida não tem segunda chance: o
     * quadro seguinte só toca nas áreas sujas. O pixel antigo fica.
     *
     * Num LCD isso apareceria como borrão; num AMOLED os pixels são luz
     * própria e a sobra fica nítida, indistinguível de conteúdo válido. Foi o
     * que se viu: relógio, painel e mascote empilhados na mesma tela, todos
     * legíveis, todos restos de arranjos anteriores.
     *
     * O custo é um quadro cheio por TROCA — não por quadro. Trocar de modo
     * acontece na casa de segundos; redesenhar 480x480 uma vez é irrelevante
     * perto de conviver com lixo permanente na tela. */
    bool trocou_modo   = (repouso != g_em_repouso);
    bool trocou_layout = (!repouso && n != g_qtd);
    if (trocou_modo || trocou_layout) {
        lv_obj_invalidate(lv_screen_active());
    }

    if (repouso != g_em_repouso) {
        g_em_repouso = repouso;
        lv_obj_t *r[] = {g_hora, g_dia, g_icone, g_temp, g_cond, g_maxmin};
        for (size_t i = 0; i < sizeof(r) / sizeof(r[0]); i++) {
            if (repouso) lv_obj_remove_flag(r[i], LV_OBJ_FLAG_HIDDEN);
            else         lv_obj_add_flag(r[i], LV_OBJ_FLAG_HIDDEN);
        }
        if (repouso) {
            for (int i = 0; i < WISP_MAX_SESSIONS; i++) {
                /* A foto entra aqui pelo mesmo motivo que a chama entrou:
                 * e IRMA do corpo, nao filha, entao nao some por heranca.
                 * Sem isto ela fica pairando sobre o relogio — armadilha que
                 * ja pegou o rodape e a chama antes dela. */
                lv_obj_t *o[] = {g_m[i].corpo, g_m[i].wisp, g_m[i].detail,
                                 g_m[i].project, g_m[i].chama, g_m[i].foto,
                                 g_m[i].braco[0], g_m[i].braco[1], g_m[i].provider_badge};
                for (size_t k = 0; k < sizeof(o) / sizeof(o[0]); k++)
                    if (o[k]) lv_obj_add_flag(o[k], LV_OBJ_FLAG_HIDDEN);
            }
            for (int k = 0; k < QTD_INTERROG; k++)
                lv_obj_add_flag(g_interrog[k], LV_OBJ_FLAG_HIDDEN);
        } else {
            g_qtd = -1;   /* força reaplicar o layout ao voltar */
        }
    }

    if (!repouso) {
        if (n != g_qtd) {
            g_qtd = n;
            aplicar_layout(n);
        }
        /* Sem sessão e sem relógio (o bridge caiu antes de mandar a hora):
         * mostramos um mascote ocioso EXPLÍCITO. Ler d->sessions[0] aqui
         * pegaria lixo — quem chama passa um global que guarda a última
         * sessão vista, e a tela exibiria um fantasma de algo já encerrado. */
        static const wisp_session_t VAZIA = {.state = WISP_IDLE};
        /* Prioridade: quem PAROU esperando voce fala primeiro. Trabalhando
         * pode aguardar; travado, nao. */
        static const wisp_state_t URGENCIA[] = {
            WISP_ASKING, WISP_WAITING, WISP_ERROR,
            WISP_TOOL, WISP_WORKING, WISP_DONE,
        };
        int esc = 0;
        for (size_t u = 0; u < sizeof(URGENCIA)/sizeof(URGENCIA[0]); u++) {
            bool achou = false;
            for (int k = 0; k < d->session_count; k++)
                if (d->sessions[k].state == URGENCIA[u]) { esc = k; achou = true; break; }
            if (achou) break;
        }
        for (int i = 0; i < n; i++) {
            const wisp_session_t *s = sem_sessao ? &VAZIA : &d->sessions[esc];
            mascote_t *m = &g_m[i];
            m->alvo = s->state;

            bool codex = strcmp(s->provider, "codex") == 0;
            bool claude = strcmp(s->provider, "claude") == 0;
            if (!sem_sessao && s->state != WISP_OFFLINE && (codex || claude)) {
                if (strcmp(m->ult_provider, s->provider) != 0) {
                    snprintf(m->ult_provider, sizeof(m->ult_provider), "%s", s->provider);
                    lv_label_set_text(m->provider_badge, codex ? WISP_ICON_CODEX : WISP_ICON_CLAUDE);
                    lv_obj_set_style_bg_color(m->provider_badge,
                        codex ? lv_color_make(35, 154, 140) : lv_color_make(217, 119, 87), 0);
                    ESP_LOGI(TAG, "mascot provider: %s", s->provider);
                }
                lv_obj_remove_flag(m->provider_badge, LV_OBJ_FLAG_HIDDEN);
            } else {
                lv_obj_add_flag(m->provider_badge, LV_OBJ_FLAG_HIDDEN);
            }

            const char *txt = s->detail[0] ? s->detail : NOME[s->state];
            if (strncmp(txt, m->ult_detalhe, sizeof(m->ult_detalhe)) != 0) {
                snprintf(m->ult_detalhe, sizeof(m->ult_detalhe), "%s", txt);
                lv_label_set_text(m->detail, txt);
            }
            /* Quando a sessao precisa de voce, a linha de estado ganha a mesma
             * luz do rosto — ambar esperando, lilas pedindo permissao — em vez
             * do branco de todo o resto, e o >_ do painel unico acende junto.
             * Nas tres placas: estilo nao muda por placa. */
            const bool chama = s->state == WISP_WAITING || s->state == WISP_ASKING;
            cor_se_mudou(m->detail, chama ? luz(s->state) : lv_color_make(230, 233, 238), false);
            if (i == 0 && g_chamado != (chama ? (int) s->state : -1)) {
                g_chamado = chama ? (int) s->state : -1;
                repintar_terminal();
            }
            /* TODAS as sessoes, uma por linha, em vez de "projeto  +N".
             *
             * O "+N" dizia QUANTAS outras existiam e nunca QUAIS — e saber
             * quais e justamente o que se quer de longe, quando ha varios
             * projetos abertos ao mesmo tempo. O mascote continua sendo um so
             * (ver a decisao logo acima): a lista nao divide a tela, ela nomeia
             * o que esta rodando.
             *
             * O "> " marca a sessao que o mascote esta representando — a mais
             * urgente pelo critere de URGENCIA. Sem a marca, ver quatro nomes e
             * uma cara so deixa a pergunta "a cara e de qual deles?".
             *
             * ASCII puro no marcador porque as Montserrat embutidas no LVGL
             * cobrem so ASCII: um "›" bonito sairia como quadrado vazio. */
            char lista[200];
            lista[0] = '\0';
            int usado = 0;
            int mostrar = d->session_count;
            if (mostrar > WISP_MAX_SESSIONS) mostrar = WISP_MAX_SESSIONS;
            for (int k = 0; k < mostrar; k++) {
                int w = snprintf(lista + usado, sizeof(lista) - usado, "%s%s%.24s",
                                 k ? "\n" : "", k == esc ? "> " : "  ",
                                 d->sessions[k].project);
                if (w < 0) break;
                usado += w;
                if (usado >= (int) sizeof(lista) - 1) { usado = sizeof(lista) - 1; break; }
            }
            /* Mais sessoes do que caberia na lista: o resto volta a ser contagem.
             * Nao e o caso comum — WISP_MAX_SESSIONS e 4 e o bridge raramente
             * passa disso —, mas silenciar as excedentes seria mentir sobre o
             * que esta rodando. */
            if (d->session_count > mostrar && usado < (int) sizeof(lista) - 1) {
                snprintf(lista + usado, sizeof(lista) - usado, "\n  +%d",
                         d->session_count - mostrar);
            }
            /* FONTE PELA QUANTIDADE DE LINHAS, e a conta e o motivo.
             *
             * Com o mascote em 306px a lista comeca em y=395 e tem 75px ate a
             * borda util. No montserrat_24 uma linha mede 28px: cabem duas.
             * Tres ou quatro linhas nessa fonte sairiam da tela ou entrariam por
             * baixo da moldura — e some justamente o nome que se quis ler.
             *
             * Entao: 24 ate duas sessoes (o caso comum, e o tamanho pedido), 16
             * de tres em diante, onde quatro linhas de 19px fecham em 471. A
             * alternativa seria cortar a lista com um "+N", e ai a fonte grande
             * custaria a informacao — trocar o tamanho e o menor dos dois males.
             *
             * A troca invalida a tela inteira porque mudar de fonte muda a
             * ALTURA do label: em modo parcial num AMOLED, a area que ele
             * deixa de ocupar continua acesa com o texto velho. */
            static int ult_linhas = -1;
            if (mostrar != ult_linhas) {
                ult_linhas = mostrar;
                lv_obj_set_style_text_font(m->project,
                    mostrar <= 2 ? &lv_font_montserrat_24 : &lv_font_montserrat_16, 0);
                lv_obj_invalidate(lv_screen_active());
            }

            static char ult_lista[200];
            if (strcmp(lista, ult_lista) != 0) {
                snprintf(ult_lista, sizeof(ult_lista), "%s", lista);
                lv_label_set_text(m->project, lista);
            }
        }
    }

    /* Relogio e tempo: na tela de repouso, ou sempre, nos addons do painel unico. */
    if (repouso || g_painel_unico) {
        char tmp[36];
        /* A hora muda uma vez por minuto; a consulta acontece 100 vezes nesse
         * intervalo. Sem guarda, 100 invalidacoes para o mesmo texto. */
        static char ult_hora[8], ult_dia[20];
        if (strcmp(d->clock, ult_hora) != 0) {
            snprintf(ult_hora, sizeof(ult_hora), "%s", d->clock);
            lv_label_set_text(g_hora, d->clock);
        }
        if (strcmp(d->day, ult_dia) != 0) {
            snprintf(ult_dia, sizeof(ult_dia), "%s", d->day);
            lv_label_set_text(g_dia, d->day);
        }
        if (d->has_weather) {
            /* ARMADILHA DO C: \x consome todos os dígitos hex seguintes.
             * Em "%d\xC2\xB0C" o 'C' é hex válido e some junto com o grau.
             * Fechar o literal antes do 'C' encerra o escape. */
            static int ult_t = -999, ult_hi = -999, ult_lo = -999;
            if (d->temp != ult_t || d->temp_max != ult_hi || d->temp_min != ult_lo) {
                ult_t = d->temp; ult_hi = d->temp_max; ult_lo = d->temp_min;
                snprintf(tmp, sizeof(tmp), "%d\xC2\xB0" "C", d->temp);
                lv_label_set_text(g_temp, tmp);
                lv_label_set_text(g_cond, d->condition);
                snprintf(tmp, sizeof(tmp), "max %d\xC2\xB0   min %d\xC2\xB0",
                         d->temp_max, d->temp_min);
                lv_label_set_text(g_maxmin, tmp);
            }
            if (strcmp(d->icon, g_icone_atual) != 0) {
                snprintf(g_icone_atual, sizeof(g_icone_atual), "%s", d->icon);
                montar_icone(d->icon);
            }
        }
    }

    memcpy(g_limites[0], d->limits, sizeof(g_limites[0]));
    memcpy(g_limites[1], d->extra_limits, sizeof(g_limites[1]));
    g_qtd_limites[0] = d->limit_count;
    g_qtd_limites[1] = d->extra_limit_count;
    g_idade_limites[0] = d->limits_age_s;
    g_idade_limites[1] = d->extra_limits_age_s;
    if (!g_qtd_limites[1]) g_limites_extras = false;
    atualizar_limites();

    bsp_display_unlock();
}

/* Que limite o cartao i mostra. Nas telas de 480, o da pagina da vez; no painel
 * unico, as duas paginas em sequencia — as principais primeiro. NULL = vazio. */
static const wisp_limit_t *limite_do_cartao(int i)
{
    if (!g_painel_unico) {
        const int page = g_limites_extras ? 1 : 0;
        return (i < g_qtd_limites[page] && i < MAX_BARRAS) ? &g_limites[page][i] : NULL;
    }
    const int n0 = LV_MIN(g_qtd_limites[0], MAX_BARRAS);
    if (i < n0) return &g_limites[0][i];
    i -= n0;
    return (i < LV_MIN(g_qtd_limites[1], MAX_BARRAS)) ? &g_limites[1][i] : NULL;
}

/* Chamado apenas com o mutex do LVGL ja adquirido. */
static void atualizar_limites(void)
{
    int page = g_limites_extras ? 1 : 0;
    int count = g_qtd_limites[page], age = g_idade_limites[page];
    if (g_painel_unico) {
        count = LV_MIN(g_qtd_limites[0], MAX_BARRAS) + LV_MIN(g_qtd_limites[1], MAX_BARRAS);
        /* Frescor da leitura MAIS VELHA das duas, que e o criterio que o bridge
         * ja usa dentro de cada pagina. */
        if (age >= 0 && g_qtd_limites[1] > 0 && g_idade_limites[1] > age)
            age = g_idade_limites[1];
    }
    if (count > g_qtd_cards) count = g_qtd_cards;
    /* —— painel de limites ——
     * Com guarda de mudanca. Sem ela reescreviamos 4 barras x 4 rotulos a
     * cada consulta (600ms), cada lv_label_set_text invalidando area, tudo
     * isso SEGURANDO o mutex do LVGL. A task do LVGL, que e quem le o touch,
     * ficava sem rodar — e o deslize demorava segundos para pegar. */
    uint32_t assinatura = (uint32_t) count * 2654435761u + g_limites_extras;
    assinatura = assinatura * 31u + (uint32_t) (g_qtd_limites[1] > 0);
    for (int i = 0; i < count; i++) {
        const wisp_limit_t *b = limite_do_cartao(i);
        if (!b) break;
        assinatura = assinatura * 31u + (uint32_t) b->pct;
        assinatura = assinatura * 31u + (uint32_t) b->active;
        assinatura = assinatura * 31u + (uint32_t) b->elapsed_pct;
        for (const char *c = b->provider; *c; c++) assinatura = assinatura * 31u + (uint8_t) *c;
        for (const char *c = b->label; *c; c++) assinatura = assinatura * 31u + (uint8_t) *c;
        for (const char *c = b->resets_in; *c; c++) assinatura = assinatura * 31u + (uint8_t) *c;
        for (const char *c = b->severity; *c; c++) assinatura = assinatura * 31u + (uint8_t) *c;
    }
    assinatura = assinatura * 31u + (age < 0 ? UINT32_MAX : (uint32_t)(age / 60));

    /* Primeiro update explicito: qualquer uint32 pode ser uma hash valida.
     * Mesmo sem limites, a primeira leitura precisa esconder os cartoes vazios
     * e mostrar "limits unavailable". */
    static bool primeiro_update = true;
    static uint32_t ult_assinatura = 0;
    if (primeiro_update || assinatura != ult_assinatura) {
        primeiro_update = false;
        ult_assinatura = assinatura;
        lv_label_set_text(g_titulo_limites, g_limites_extras ? "MORE LIMITS" : "USAGE LIMITS");

        /* Quantidade de limites mudou: reposiciona a pilha e limpa a tela.
         *
         * O invalidate nao e zelo. Em modo PARCIAL num AMOLED, esconder objeto
         * nao apaga pixel — apenas marca a area como suja para alguem
         * redesenhar. Cartao que sai de cena, ou que se move, deixa o desenho
         * antigo ACESO no lugar, indistinguivel de conteudo valido. E a mesma
         * armadilha que a troca de arranjo dos mascotes documenta. */
        static int ult_quantos = -1;
        if (count != ult_quantos) {
            ult_quantos = count;
            posicionar_cards(count);
            lv_obj_invalidate(g_tile_painel);
        }

        for (int i = 0; i < g_qtd_cards; i++) {
            const wisp_limit_t *b = i < count ? limite_do_cartao(i) : NULL;
            if (!b) {
                lv_obj_add_flag(g_card[i], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            lv_obj_remove_flag(g_card[i], LV_OBJ_FLAG_HIDDEN);

            char tmp[40];
            snprintf(tmp, sizeof(tmp), "%d%%", b->pct);
            lv_label_set_text(g_bar_pct[i], tmp);

            /* Identidade do provedor na tag; consumo continua na barra. */
            bool codex = strcmp(b->provider, "codex") == 0 || strncmp(b->label, "Codex ", 6) == 0;
            snprintf(tmp, sizeof(tmp), "%s %s", codex ? WISP_ICON_CODEX : WISP_ICON_CLAUDE, b->label);
            lv_label_set_text(g_bar_rotulo[i], tmp);
            lv_obj_set_style_bg_color(g_bar_rotulo[i],
                codex ? lv_color_make(35, 154, 140) : lv_color_make(217, 119, 87), 0);
            lv_obj_set_style_text_color(g_bar_rotulo[i], lv_color_make(20, 24, 28), 0);

            lv_bar_set_value(g_bar[i], b->pct, LV_ANIM_OFF);
            lv_obj_set_style_bg_color(g_bar[i], cor_do_pct(b->pct), LV_PART_INDICATOR);
            posicionar_ritmo(g_bar_ritmo[i], g_bar_marca[i], b->elapsed_pct);

            if (b->resets_in[0]) {
                snprintf(tmp, sizeof(tmp), "resets in %s", b->resets_in);
                lv_label_set_text(g_bar_reset[i], tmp);
            } else {
                lv_label_set_text(g_bar_reset[i], "");
            }
        }

        char fr[48];
        if (age < 0) snprintf(fr, sizeof(fr), "limits unavailable");
        else snprintf(fr, sizeof(fr), "%d min ago%s", age / 60,
                      g_painel_unico ? ""   /* sem paginas, sem gesto a ensinar */
                      : g_limites_extras ? " - swipe up" : g_qtd_limites[1] ? " - swipe down" : "");
        lv_label_set_text(g_frescor, fr);
        lv_obj_set_style_text_color(g_frescor,
            age > 900 ? lv_color_make(232, 193, 90)
                                     : lv_color_make(120, 128, 140), 0);
    }

}

void ui_swipe(int direcao)
{
    if (!g_tv || direcao == 0) return;

    /* MUTEX. Nao e opcional e nao e paranoia: esta funcao e chamada da task
     * dos botoes, e mexer em objeto do LVGL fora do mutex ja travou esta
     * placa uma vez hoje — o watchdog pegou a task de rede presa dentro de
     * lv_inv_area(), numa lista de invalidacao corrompida por corrida com o
     * render. O sintoma nao parece nada com "esqueci um lock". */
    bsp_display_lock(-1);

    lv_obj_t *atual = lv_tileview_get_tile_active(g_tv);
    int i = 0;
    for (int k = 0; k < QTD_TELAS; k++) if (g_telas[k] == atual) { i = k; break; }

    /* Para na ponta em vez de dar a volta. O deslizar ja se comporta assim —
     * nao ha tela a direita do painel — e dois gestos para a mesma navegacao
     * precisam concordar, senao o botao parece bugado para quem usa os dois. */
    int destino = i + direcao;
    if (destino < 0 || destino >= QTD_TELAS) { bsp_display_unlock(); return; }

    lv_tileview_set_tile(g_tv, g_telas[destino], LV_ANIM_ON);
    bsp_display_unlock();
}
