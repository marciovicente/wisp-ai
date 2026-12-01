/* Perfil da placa — o único lugar do firmware que sabe QUAL placa é esta.
 *
 * POR QUE ESTE ARQUIVO EXISTE
 * ---------------------------
 * O firmware roda em três placas: a ESP32-S3-Touch-AMOLED-2.16 e a
 * ESP32-C6-Touch-AMOLED-2.16, irmãs com o MESMO painel (CO5300 480x480), o
 * mesmo touch, a mesma IMU e o mesmo PMIC; e a ESP32-P4-WIFI6-Touch-LCD-5, com
 * um LCD MIPI-DSI de 720x1280 e nada daquilo além do touch.
 *
 * Sem um lugar como este, cada diferença virava um `#if CONFIG_IDF_TARGET_*`
 * onde ela aparecia, espalhado por main.c e ui.c. O efeito colateral é o que
 * incomoda de verdade: mudanças de ESTILO acabavam presas ao chip, e a mesma
 * melhoria de interface tinha de ser feita duas vezes, ou só existia numa das
 * placas.
 *
 * A REGRA
 * -------
 * Aqui entra só o que é fato da PLACA: pinos, memória, como um sensor está
 * montado, como o painel recebe os pixels. Interface, layout, cores, tamanho de
 * fonte — nada disso mora aqui. O ui.c decide o layout pelo TAMANHO DA TELA que
 * o LVGL reporta, nunca pelo chip: um 480x480 recebe as duas páginas de sempre,
 * uma tela que comporta tudo recebe o painel único. Se você se pegar querendo
 * acrescentar uma medida de tela a este arquivo, o lugar dela é o ui.c.
 *
 * Cada valor abaixo foi MEDIDO na placa correspondente, não lido de
 * documentação. Onde a documentação e a medição discordaram, quem ganhou foi a
 * medição — e está anotado.
 */
#pragma once

#include "driver/gpio.h"

#if CONFIG_IDF_TARGET_ESP32C6

#define BOARD_NOME              "ESP32-C6-Touch-AMOLED-2.16"

/* Sem PSRAM: o C6 não tem interface para ela. Consequências diretas — a pilha
 * da task do LVGL não pode ser pedida lá (a criação falharia e o display nunca
 * subiria), e o buffer de desenho já nasce onde o DMA lê, o que dispensa o
 * buffer de rebote que aperta o S3. */
#define BOARD_TEM_PSRAM         0

/* 40 linhas: 480*40*2 = 38KB, contra 127KB de RAM interna livres com o display
 * de pé. Mais alto que no S3 justamente por não haver PSRAM no caminho. */
#define BOARD_LVGL_LINHAS       40

/* Painel CO5300 por QSPI. Ver o bloco do S3, que vale igual aqui. */
#define BOARD_PAINEL_DSI        0
#define BOARD_DISPLAY_HW_CFG    {.max_transfer_sz = BSP_LCD_H_RES * BOARD_LVGL_LINHAS * 2}
#define BOARD_ROTACAO_PADRAO    0
#define BOARD_COR_SATURACAO     100   /* AMOLED: as cores já saem vivas */

/* Botões. O da direita é o GPIO10 e isso foi MEDIDO: toda a documentação desta
 * placa (a oficial e a nossa) põe o KEY no GPIO18, onde não existe botão algum
 * — o pino não se move. Achado varrendo os pinos livres em entrada com pull-up
 * e vendo qual desce sob o dedo.
 *
 * O do meio é o PWR e não é GPIO: chega como bit de interrupção no AXP2101. */
#define BOARD_TEM_BOTOES        1
#define BOARD_BTN_BAIXO         GPIO_NUM_9    /* BOOT, esquerda */
#define BOARD_BTN_ALTO          GPIO_NUM_10   /* KEY, direita */
#define BOARD_BTN_MEIO_VIA_PMIC 1
#define BOARD_BTN_MEIO          GPIO_NUM_NC
#define BOARD_BTN_ATIVO         0             /* repousam em 1, descem ao apertar */
#define BOARD_BTN_MEIO_ATIVO    0             /* não se aplica: vem do PMIC */

/* A IMU é o mesmo QMI8658, montado em outra orientação: o eixo Y sai com sinal
 * oposto ao do S3. Sintoma de não tratar: as duas posições de lado trocadas
 * entre si, e como uma é a outra mais meia volta, as duas aparecem de cabeça
 * para baixo enquanto as verticais ficam certas. */
#define BOARD_IMU_Y_INVERTE     1

/* O módulo do painel está montado meia volta virado em relação ao do S3: com a
 * rotação já escolhendo o lado certo, as QUATRO posições apareciam invertidas,
 * todas pelo mesmo tanto. */
#define BOARD_PAINEL_MEIA_VOLTA 1

#elif CONFIG_IDF_TARGET_ESP32P4

#define BOARD_NOME              "ESP32-P4-WIFI6-Touch-LCD-5"

/* 32MB de PSRAM no próprio encapsulamento: os três frame buffers do painel
 * (720*1280*2 = 1,8MB cada) e o buffer do LVGL moram lá, e nada aqui disputa
 * RAM interna como no S3. */
#define BOARD_TEM_PSRAM         1
#define BOARD_LVGL_LINHAS       80

/* LCD HX8394 por MIPI-DSI, nativo em RETRATO (720 de largura, 1280 de altura).
 *
 * Isso muda quem gira a imagem. O DSI em modo vídeo não tem MADCTL que troque
 * linha por coluna, então a rotação de 90 graus não existe no painel: quem gira
 * é o esp_lvgl_adapter, copiando cada área desenhada para o frame buffer com o
 * PPA, e o LVGL já nasce com a tela deitada (1280x720). Por consequência:
 *   - o adapter exige um modo anti-tearing com frame buffers (TRIPLE_PARTIAL);
 *     com NONE ele recusa qualquer rotação;
 *   - a rotação é fixa no boot — o adapter não tem chamada para trocá-la depois;
 *   - o touch NÃO gira junto (o adapter não mexe nele) e precisa dos flags certos
 *     para a rotação escolhida — main.c deriva da mesma tabela do adapter;
 *   - o arredondamento par/ímpar das áreas é exigência do CO5300, não deste
 *     painel, e fica de fora.
 *
 * BOARD_DISPLAY_HW_CFG vazio porque o BSP desta placa não lê nada dele: a
 * struct dele é literalmente `{ int dummy; }`. */
#define BOARD_PAINEL_DSI        1
#define BOARD_DISPLAY_HW_CFG    {0}

/* Realce de saturação, em %. O mesmo RGB que no AMOLED sai vivo, neste LCD IPS
 * sai lavado: gama de cor menor e preto que é cinza-azulado, porque o backlight
 * vaza. O laranja do Claude e o verde-azulado do Codex foram os primeiros a
 * reclamar, na tela, ao lado da placa AMOLED. É fato do PAINEL — como uma curva
 * de gama —, então mora aqui, e as cores do ui.c continuam as mesmas nas três.
 * main.c aplica isto numa tabela RGB565 antes de cada área ir para o painel;
 * cinzas, branco e preto não mudam. 100 = desligado. */
#define BOARD_COR_SATURACAO     140

/* Deitada (paisagem). MEDIDO na bancada: 90 deixa a imagem de pé com o cabo USB
 * saindo pela direita. O padrão vale quando a NVS não diz outra coisa — a chave
 * "rot", gravada por `provision_wifi.py --rotation`, escolhe 0/90/180/270.
 * Sem IMU nesta placa, não há como descobrir sozinho. */
#define BOARD_ROTACAO_PADRAO    90

/* NÃO MEDIDO: vem do BSP, que declara BSP_CAPS_BUTTONS 0. O BOOT (GPIO35) é pino
 * de strapping e o outro botão é o RESET. Os pinos abaixo existem só para o
 * código comum compilar; a task dos botões nem é criada. */
#define BOARD_TEM_BOTOES        0
#define BOARD_BTN_BAIXO         GPIO_NUM_NC
#define BOARD_BTN_ALTO          GPIO_NUM_NC
#define BOARD_BTN_MEIO_VIA_PMIC 0
#define BOARD_BTN_MEIO          GPIO_NUM_NC
#define BOARD_BTN_ATIVO         0
#define BOARD_BTN_MEIO_ATIVO    0

/* Sem IMU nem PMIC, CONFIRMADO no boot: as sondas no I2C não acham nada (o
 * QMI8658 em nenhum dos dois endereços, nada em 0x34) e o firmware segue sem
 * rotação automática e sem bateria — que é a verdade desta placa. */
#define BOARD_IMU_Y_INVERTE     0
#define BOARD_PAINEL_MEIA_VOLTA 0

#else   /* ESP32-S3-Touch-AMOLED-2.16 */

#define BOARD_NOME              "ESP32-S3-Touch-AMOLED-2.16"

#define BOARD_TEM_PSRAM         1

/* 2 linhas, e o número é baixo por um motivo que não existe no C6: com o buffer
 * na PSRAM, cada flush paga um buffer de rebote em RAM interna alocado na hora,
 * e sob fragmentação essa alocação falha — flush que falha deixa o pixel velho
 * na tela, indistinguível de corrupção. Foi 16, depois 8, depois 4. Ao alternar
 * os limites com WiFi ativo, 4 ainda causou ESP_ERR_NO_MEM no SPI e no socket.
 * Duas linhas liberam 1920 bytes e limitam o rebote ao mesmo tamanho. */
#define BOARD_LVGL_LINHAS       2

/* Painel CO5300 por QSPI, quadrado. Quem gira é o próprio painel, pelo MADCTL,
 * guiado pela IMU — o adapter não gira interface "OTHER" e fica em 0 grau.
 *
 * max_transfer_sz é o teto de um flush no barramento SPI, e é ele que limita o
 * buffer de rebote descrito acima. */
#define BOARD_PAINEL_DSI        0
#define BOARD_DISPLAY_HW_CFG    {.max_transfer_sz = BSP_LCD_H_RES * BOARD_LVGL_LINHAS * 2}
#define BOARD_ROTACAO_PADRAO    0
#define BOARD_COR_SATURACAO     100   /* AMOLED: as cores já saem vivas */

/* Os três são GPIO nesta placa, e os pinos foram medidos: o BSP declara
 * BSP_CAPS_BUTTONS 0 e não documenta nenhum.
 *
 * ATENÇÃO à polaridade: as pontas repousam em 1 e descem ao apertar; o do meio
 * repousa em 0 e SOBE. Assumir "botão é ativo em nível baixo" funcionaria para
 * dois dos três. */
#define BOARD_TEM_BOTOES        1
#define BOARD_BTN_BAIXO         GPIO_NUM_0    /* também é o pino de BOOT */
#define BOARD_BTN_ALTO          GPIO_NUM_18
#define BOARD_BTN_MEIO_VIA_PMIC 0
#define BOARD_BTN_MEIO          GPIO_NUM_16
#define BOARD_BTN_ATIVO         0
#define BOARD_BTN_MEIO_ATIVO    1

#define BOARD_IMU_Y_INVERTE     0
#define BOARD_PAINEL_MEIA_VOLTA 0

#endif
