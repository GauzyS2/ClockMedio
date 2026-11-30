// ClockMédio - Firmware principal para ESP32-S3

#include <WiFi.h>
#include <WiFiManager.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <time.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include "pagina.h"

#define MAX_ALARMES 10
#define MAX_LOGS    30
#define PADRAO       0
#define DIAS         1

#define LOG_VAZIO    0
#define LOG_TOMADO   1
#define LOG_PERDIDO  2
#define LOG_ATRASADO 3

// Tempos (em milissegundos)
#define TEMPO_RESET_WIFI     10000UL  // 10 segundos
#define TEMPO_TAMPA_ABERTA    5000UL  // 5 segundos
#define TEMPO_LIMITE_ALARME 300000UL  // 5 minutos
#define TEMPO_APAGAR_TELA   120000UL  // 2 minutos de inatividade para apagar a tela

// Display (Hardware SPI + BLK no pino 18) — Modo Vertical 128x160 (Alto Contraste)
#define TFT_SCK 12
#define TFT_SDA 11
#define TFT_CS  10
#define TFT_RS   8
#define TFT_RST  9
#define TFT_BLK 18
#define BRILHO_TELA 255  // 0 a 255

// Buzzers
#define BUZZER1 38
#define BUZZER2 39
#define BUZZER3 40

// Botoes e sensor de fim de curso
#define BOTAO1 0
#define BOTAO2 45
#define TAMPA  21

Adafruit_ST7735 tft = Adafruit_ST7735(TFT_CS, TFT_RS, TFT_RST);
WebServer server(80);
Preferences memoria;

enum TelaAtual {
  TELA_NENHUMA,
  TELA_RELOGIO,
  TELA_ALARME,
  TELA_CONFIRMACAO,
  TELA_WIFI
};

enum EstadoAlarme {
  ALARME_INATIVO,
  ALARME_TOCANDO,
  ALARME_SILENCIADO,
  ALARME_CONFIRMACAO
};

struct Alarme {
  uint8_t usado;
  uint8_t tipo;
  uint8_t hora;
  uint8_t minuto;
  uint8_t intervalo;
  char dias[8];
  char nome[33];
};

struct RegistroLog {
  uint8_t status;      // 0 = vazio, 1 = tomado, 2 = perdido, 3 = atrasado
  uint8_t horaAlarme;
  uint8_t minAlarme;
  uint32_t timestamp;
  char nome[33];
};

Alarme alarmes[MAX_ALARMES];
RegistroLog logs[MAX_LOGS];

TelaAtual telaAtual = TELA_NENHUMA;
EstadoAlarme estadoAlarme = ALARME_INATIVO;
char nomeAlarmeAtual[33] = "";
uint8_t horaAlarmeAtual = 0;
uint8_t minAlarmeAtual = 0;
bool logPendenteAtual = false;
bool tampaJaFechou = false;
bool telaAcesa = true;
bool ultimoEstadoTampa = false;
unsigned long inicioAlarme = 0;
unsigned long inicioTampaAberta = 0;
unsigned long ultimaAtividadeTela = 0;
int ultimoMinutoChecado = -1;
int ultimoMinutoExibido = -1;
int ultimoEstadoDica = -1;

const char* DIAS_SEMANA[7] = {"DOM", "SEG", "TER", "QUA", "QUI", "SEX", "SAB"};

void carregarAlarmes() {
  memset(alarmes, 0, sizeof(alarmes));
  if (memoria.getBytesLength("lista") == sizeof(alarmes)) {
    memoria.getBytes("lista", alarmes, sizeof(alarmes));
  }
}

void salvarAlarmes() {
  memoria.putBytes("lista", alarmes, sizeof(alarmes));
}

void carregarLogs() {
  memset(logs, 0, sizeof(logs));
  if (memoria.getBytesLength("logs") == sizeof(logs)) {
    memoria.getBytes("logs", logs, sizeof(logs));
  }
}

void salvarLogs() {
  memoria.putBytes("logs", logs, sizeof(logs));
}

void registrarLog(uint8_t status, const char* nome, uint8_t horaAlarme, uint8_t minAlarme, time_t agora) {
  memmove(&logs[1], &logs[0], sizeof(RegistroLog) * (MAX_LOGS - 1));
  memset(&logs[0], 0, sizeof(RegistroLog));
  logs[0].status = status;
  logs[0].horaAlarme = horaAlarme;
  logs[0].minAlarme = minAlarme;
  logs[0].timestamp = (uint32_t)agora;
  strncpy(logs[0].nome, nome, sizeof(logs[0].nome) - 1);
  logs[0].nome[sizeof(logs[0].nome) - 1] = '\0';
  salvarLogs();
}

void copiarNome(char* destino, String origem) {
  origem.trim();
  int n = 0;
  for (unsigned int i = 0; i < origem.length() && n < 32; i++) {
    char c = origem[i];
    if (c >= 32 && c <= 126 && c != '"' && c != '\\') {
      destino[n++] = c;
    }
  }
  destino[n] = '\0';
}

bool horaValida() {
  return time(nullptr) > 1700000000UL;
}

bool alarmeEstaNaHora(const Alarme& a, int minutoDoDia, int diaSemana) {
  int minutoDoAlarme = a.hora * 60 + a.minuto;
  if (a.tipo == DIAS) {
    return a.dias[diaSemana] == '1' && minutoDoDia == minutoDoAlarme;
  }
  if (a.intervalo == 0) return false;
  int passou = (minutoDoDia - minutoDoAlarme + 1440) % 1440;
  return passou % (a.intervalo * 60) == 0;
}

// ---------- Controle de energia da tela ----------

void acordarTela() {
  ultimaAtividadeTela = millis();
  if (!telaAcesa) {
    telaAcesa = true;
    analogWrite(TFT_BLK, BRILHO_TELA);
    telaAtual = TELA_NENHUMA;
    ultimoMinutoExibido = -1;
  }
}

void apagarTela() {
  if (!telaAcesa) return;
  telaAcesa = false;
  tft.fillScreen(ST77XX_BLACK);
  analogWrite(TFT_BLK, 0);
}

// ---------- Helpers visuais (128x160 vertical — Fundo preto, texto branco) ----------

void centralizarTexto(const char* texto, int y, uint8_t tamanho) {
  int len = strlen(texto);
  int largura = len > 0 ? (len * 6 * tamanho - tamanho) : 0;
  int x = (tft.width() - largura) / 2;
  if (x < 0) x = 0;
  tft.setTextSize(tamanho);
  tft.setTextColor(ST77XX_WHITE, ST77XX_BLACK);
  tft.setCursor(x, y);
  tft.print(texto);
}

void desenharNomeCentralizado(const char* nome, int yCentro, bool permitirDuasLinhasGrandes) {
  char fallback[16];
  const char* texto = nome;
  if (texto == nullptr || texto[0] == '\0') {
    snprintf(fallback, sizeof(fallback), "Alarme %02d:%02d", horaAlarmeAtual, minAlarmeAtual);
    texto = fallback;
  }

  int len = strlen(texto);

  // Cabe em 1 linha grande (ate 10 caracteres)
  if (len <= 10) {
    centralizarTexto(texto, yCentro - 8, 2);
    return;
  }

  // Tenta 2 linhas grandes (ate 21 caracteres divididos no espaco)
  if (permitirDuasLinhasGrandes && len <= 21) {
    int melhorEspaco = -1;
    int melhorDif = 999;
    for (int i = 1; i < len - 1; i++) {
      if (texto[i] == ' ' && i <= 10 && (len - i - 1) <= 10) {
        int dif = abs(i - (len - i - 1));
        if (dif < melhorDif) {
          melhorDif = dif;
          melhorEspaco = i;
        }
      }
    }
    if (melhorEspaco > 0) {
      char l1[12], l2[12];
      strncpy(l1, texto, melhorEspaco);
      l1[melhorEspaco] = '\0';
      strncpy(l2, texto + melhorEspaco + 1, sizeof(l2) - 1);
      l2[sizeof(l2) - 1] = '\0';
      centralizarTexto(l1, yCentro - 18, 2);
      centralizarTexto(l2, yCentro + 2, 2);
      return;
    }
  }

  // Cabe em 1 linha pequena (ate 20 caracteres)
  if (len <= 20) {
    centralizarTexto(texto, yCentro - 4, 1);
    return;
  }

  // Quebra em 2 linhas pequenas (ate 20 chars cada)
  int quebra = -1;
  for (int i = 20; i >= 1; i--) {
    if (i < len && texto[i] == ' ' && (len - i - 1) <= 20) {
      quebra = i;
      break;
    }
  }

  char l1[21], l2[21];
  if (quebra > 0) {
    strncpy(l1, texto, quebra);
    l1[quebra] = '\0';
    strncpy(l2, texto + quebra + 1, 20);
    l2[20] = '\0';
  } else {
    strncpy(l1, texto, 20);
    l1[20] = '\0';
    strncpy(l2, texto + 20, 20);
    l2[20] = '\0';
  }

  centralizarTexto(l1, yCentro - 10, 1);
  centralizarTexto(l2, yCentro + 2, 1);
}

void telaStatusBoot(const char* mensagem) {
  acordarTela();
  telaAtual = TELA_NENHUMA;
  tft.fillScreen(ST77XX_BLACK);
  centralizarTexto("ClockMedio", 48, 2);
  centralizarTexto(mensagem, 88, 1);
}

void mostrarHora(struct tm& t) {
  if (!telaAcesa) return;
  if (t.tm_min == ultimoMinutoExibido) return;
  ultimoMinutoExibido = t.tm_min;

  char textoData[18];
  snprintf(textoData, sizeof(textoData), "%s, %02d/%02d/%04d",
           DIAS_SEMANA[t.tm_wday], t.tm_mday, t.tm_mon + 1, t.tm_year + 1900);
  centralizarTexto(textoData, 24, 1);

  char textoHora[6];
  snprintf(textoHora, sizeof(textoHora), "%02d:%02d", t.tm_hour, t.tm_min);
  centralizarTexto(textoHora, 64, 4);
}

void telaRelogio(struct tm* tAtual = nullptr) {
  if (!telaAcesa) return;
  if (telaAtual == TELA_RELOGIO) return;
  telaAtual = TELA_RELOGIO;
  ultimoMinutoExibido = -1;

  tft.fillScreen(ST77XX_BLACK);
  centralizarTexto("clockmedio.local", 136, 1);

  if (tAtual != nullptr) {
    mostrarHora(*tAtual);
  }
}

void atualizarTituloAlarme(bool pendente) {
  tft.fillRect(0, 10, 128, 42, ST77XX_BLACK);
  if (pendente) {
    centralizarTexto("REMEDIO", 12, 2);
    centralizarTexto("PENDENTE", 32, 2);
  } else {
    centralizarTexto("TOME O", 12, 2);
    centralizarTexto("REMEDIO!", 32, 2);
  }
}

void dicaTampa(bool mostrar) {
  int estadoDesejado = mostrar ? 1 : 0;
  if (estadoDesejado == ultimoEstadoDica) return;
  ultimoEstadoDica = estadoDesejado;

  tft.fillRect(0, 124, 128, 36, ST77XX_BLACK);
  if (mostrar) {
    centralizarTexto("Feche e abra", 128, 1);
    centralizarTexto("a tampa", 140, 1);
  } else {
    centralizarTexto("Abra a tampa", 134, 1);
  }
}

void telaAlarme(const char* nome, bool mostrarDica, bool pendente = false) {
  acordarTela();
  if (telaAtual == TELA_ALARME) return;
  telaAtual = TELA_ALARME;
  ultimoEstadoDica = -1;

  tft.fillScreen(ST77XX_BLACK);
  atualizarTituloAlarme(pendente);
  desenharNomeCentralizado(nome, 86, true);
  dicaTampa(mostrarDica);
}

void telaConfirmacao(const char* nome) {
  acordarTela();
  if (telaAtual == TELA_CONFIRMACAO) return;
  telaAtual = TELA_CONFIRMACAO;

  tft.fillScreen(ST77XX_BLACK);
  centralizarTexto("Tomou o", 12, 2);
  centralizarTexto("remedio?", 32, 2);

  desenharNomeCentralizado(nome, 74, false);

  centralizarTexto("BOTAO 1: Nao", 116, 1);
  centralizarTexto("BOTAO 2: Sim", 136, 1);
}

void telaConfigurarWifi(WiFiManager* wm) {
  acordarTela();
  if (telaAtual == TELA_WIFI) return;
  telaAtual = TELA_WIFI;

  tft.fillScreen(ST77XX_BLACK);
  centralizarTexto("WI-FI:", 18, 1);
  centralizarTexto("ClockMedio", 34, 2);

  centralizarTexto("NAVEGADOR:", 98, 1);
  centralizarTexto("192.168.4.1", 116, 1);
}

void bipe(int tempo) {
  unsigned long fim = millis() + tempo;
  while (millis() < fim) {
    digitalWrite(BUZZER1, HIGH);
    digitalWrite(BUZZER2, HIGH);
    digitalWrite(BUZZER3, HIGH);
    delayMicroseconds(185);
    digitalWrite(BUZZER1, LOW);
    digitalWrite(BUZZER2, LOW);
    digitalWrite(BUZZER3, LOW);
    delayMicroseconds(185);
  }
}

bool tampaAberta() {
  return digitalRead(TAMPA) == HIGH;
}

void verificarBotaoWifi() {
  if (digitalRead(BOTAO1) != LOW) return;
  acordarTela();
  unsigned long inicio = millis();
  while (digitalRead(BOTAO1) == LOW) {
    if (millis() - inicio >= TEMPO_RESET_WIFI) {
      telaAtual = TELA_NENHUMA;
      tft.fillScreen(ST77XX_BLACK);
      centralizarTexto("Resetando", 58, 2);
      centralizarTexto("Wi-Fi...", 82, 2);
      WiFiManager wm;
      wm.resetSettings();
      delay(1000);
      ESP.restart();
    }
    delay(20);
  }
}

void verificarDisparoAlarme(const struct tm& t) {
  int minutoDoDia = t.tm_hour * 60 + t.tm_min;
  if (minutoDoDia == ultimoMinutoChecado) return;
  ultimoMinutoChecado = minutoDoDia;
  int diaSemana = (t.tm_wday + 6) % 7;

  for (int i = 0; i < MAX_ALARMES; i++) {
    if (alarmes[i].usado && alarmeEstaNaHora(alarmes[i], minutoDoDia, diaSemana)) {
      acordarTela();
      estadoAlarme = ALARME_TOCANDO;
      strncpy(nomeAlarmeAtual, alarmes[i].nome, sizeof(nomeAlarmeAtual) - 1);
      nomeAlarmeAtual[sizeof(nomeAlarmeAtual) - 1] = '\0';
      horaAlarmeAtual = t.tm_hour;
      minAlarmeAtual = t.tm_min;
      logPendenteAtual = false;
      inicioAlarme = millis();
      tampaJaFechou = !tampaAberta();
      inicioTampaAberta = 0;
      telaAtual = TELA_NENHUMA;
      telaAlarme(nomeAlarmeAtual, !tampaJaFechou, false);
      break;
    }
  }
}

void siteInicio() {
  server.send(200, "text/html; charset=utf-8", PAGINA);
}

void siteListar() {
  String resposta = "[";
  bool primeiro = true;
  for (int i = 0; i < MAX_ALARMES; i++) {
    if (!alarmes[i].usado) continue;
    if (!primeiro) resposta += ",";
    primeiro = false;
    resposta += "{\"id\":" + String(i) +
                ",\"tipo\":" + String(alarmes[i].tipo) +
                ",\"hora\":" + String(alarmes[i].hora) +
                ",\"minuto\":" + String(alarmes[i].minuto) +
                ",\"intervalo\":" + String(alarmes[i].intervalo) +
                ",\"dias\":\"" + String(alarmes[i].dias) + "\"" +
                ",\"nome\":\"" + String(alarmes[i].nome) + "\"}";
  }
  resposta += "]";
  server.send(200, "application/json", resposta);
}

void siteSalvar() {
  if (!server.hasArg("hora") || !server.hasArg("minuto") || !server.hasArg("tipo")) {
    server.send(400, "text/plain", "Dados incompletos.");
    return;
  }
  int id = server.hasArg("id") ? server.arg("id").toInt() : -1;
  int hora = server.arg("hora").toInt();
  int minuto = server.arg("minuto").toInt();
  int tipo = server.arg("tipo").toInt();
  int intervalo = server.hasArg("intervalo") ? server.arg("intervalo").toInt() : 24;
  String dias = server.arg("dias");
  String nome = server.arg("nome");

  if (hora < 0 || hora > 23 || minuto < 0 || minuto > 59) {
    server.send(400, "text/plain", "Horário inválido.");
    return;
  }
  if (tipo == PADRAO) {
    if (intervalo < 1 || intervalo > 24 || 24 % intervalo != 0) {
      server.send(400, "text/plain", "Intervalo inválido.");
      return;
    }
  } else if (tipo == DIAS) {
    if (dias.length() != 7 || dias.indexOf('1') < 0) {
      server.send(400, "text/plain", "Escolha pelo menos um dia da semana.");
      return;
    }
    intervalo = 24;
  } else {
    server.send(400, "text/plain", "Tipo inválido.");
    return;
  }

  if (id < 0) {
    for (int i = 0; i < MAX_ALARMES; i++) {
      if (!alarmes[i].usado) { id = i; break; }
    }
    if (id < 0) {
      server.send(409, "text/plain", "Limite de alarmes atingido.");
      return;
    }
  } else if (id >= MAX_ALARMES || !alarmes[id].usado) {
    server.send(404, "text/plain", "Alarme não encontrado.");
    return;
  }

  alarmes[id].usado = 1;
  alarmes[id].tipo = tipo;
  alarmes[id].hora = hora;
  alarmes[id].minuto = minuto;
  alarmes[id].intervalo = intervalo;
  for (int i = 0; i < 7; i++) {
    alarmes[id].dias[i] = (tipo == DIAS && dias[i] == '1') ? '1' : '0';
  }
  alarmes[id].dias[7] = '\0';
  copiarNome(alarmes[id].nome, nome);

  salvarAlarmes();
  server.send(200, "application/json", "{\"ok\":true}");
}

void siteExcluir() {
  int id = server.hasArg("id") ? server.arg("id").toInt() : -1;
  if (id < 0 || id >= MAX_ALARMES || !alarmes[id].usado) {
    server.send(404, "text/plain", "Alarme não encontrado.");
    return;
  }
  memset(&alarmes[id], 0, sizeof(Alarme));
  salvarAlarmes();
  server.send(200, "application/json", "{\"ok\":true}");
}

void siteLogs() {
  String resposta = "[";
  bool primeiro = true;
  for (int i = 0; i < MAX_LOGS; i++) {
    if (logs[i].status == LOG_VAZIO) continue;
    if (!primeiro) resposta += ",";
    primeiro = false;

    time_t ts = (time_t)logs[i].timestamp;
    struct tm tLog;
    localtime_r(&ts, &tLog);

    char dataHora[20];
    snprintf(dataHora, sizeof(dataHora), "%02d/%02d %02d:%02d",
             tLog.tm_mday, tLog.tm_mon + 1, tLog.tm_hour, tLog.tm_min);

    char horaProg[6];
    snprintf(horaProg, sizeof(horaProg), "%02d:%02d",
             logs[i].horaAlarme, logs[i].minAlarme);

    resposta += "{\"status\":" + String(logs[i].status) +
                ",\"nome\":\"" + String(logs[i].nome) + "\"" +
                ",\"alarme\":\"" + String(horaProg) + "\"" +
                ",\"dataHora\":\"" + String(dataHora) + "\"}";
  }
  resposta += "]";
  server.send(200, "application/json", resposta);
}

void siteLimparLogs() {
  memset(logs, 0, sizeof(logs));
  logPendenteAtual = false;
  salvarLogs();
  server.send(200, "application/json", "{\"ok\":true}");
}

void setup() {
  pinMode(BUZZER1, OUTPUT);
  pinMode(BUZZER2, OUTPUT);
  pinMode(BUZZER3, OUTPUT);
  pinMode(TAMPA, INPUT_PULLUP);
  pinMode(BOTAO1, INPUT_PULLUP);
  pinMode(BOTAO2, INPUT_PULLUP);

  // Liga o backlight no pino 18
  pinMode(TFT_BLK, OUTPUT);
  analogWrite(TFT_BLK, BRILHO_TELA);
  telaAcesa = true;
  ultimaAtividadeTela = millis();

  delay(400);
  SPI.begin(TFT_SCK, -1, TFT_SDA, TFT_CS);
  tft.initR(INITR_BLACKTAB);
  tft.setSPISpeed(4000000); // 4 MHz para estabilidade
  tft.setRotation(0);       // Modo vertical (128x160)
  tft.setTextWrap(false);

  telaStatusBoot("Conectando Wi-Fi...");

  memoria.begin("alarmes", false);
  carregarAlarmes();
  carregarLogs();

  WiFiManager wm;
  wm.setAPCallback(telaConfigurarWifi);
  wm.setConnectTimeout(20);
  wm.setConfigPortalTimeout(300);
  if (!wm.autoConnect("ClockMedio")) {
    ESP.restart();
  }
  WiFi.setSleep(false);

  telaStatusBoot("Sincronizando...");

  configTzTime("<-03>3", "pool.ntp.org", "time.google.com");
  struct tm agora;
  unsigned long inicio = millis();
  while (!getLocalTime(&agora, 500) && millis() - inicio < 15000) {
  }

  if (MDNS.begin("clockmedio")) {
    MDNS.addService("http", "tcp", 80);
  }
  server.on("/", HTTP_GET, siteInicio);
  server.on("/api/alarmes", HTTP_GET, siteListar);
  server.on("/api/salvar", HTTP_POST, siteSalvar);
  server.on("/api/excluir", HTTP_POST, siteExcluir);
  server.on("/api/logs", HTTP_GET, siteLogs);
  server.on("/api/limpar-logs", HTTP_POST, siteLimparLogs);
  server.begin();

  ultimoEstadoTampa = tampaAberta();
  acordarTela();

  struct tm tInicial;
  if (getLocalTime(&tInicial, 200)) {
    telaRelogio(&tInicial);
  } else {
    telaRelogio();
  }
}

void loop() {
  bool tampaAtual = tampaAberta();
  if (tampaAtual != ultimoEstadoTampa) {
    ultimoEstadoTampa = tampaAtual;
    acordarTela();
  }

  if (estadoAlarme != ALARME_CONFIRMACAO) {
    verificarBotaoWifi();
  }
  server.handleClient();
  if (!horaValida()) return;

  time_t agora = time(nullptr);
  struct tm t;
  localtime_r(&agora, &t);

  if (estadoAlarme == ALARME_INATIVO) {
    if (digitalRead(BOTAO2) == LOW) {
      acordarTela();
    }

    if (telaAcesa && (millis() - ultimaAtividadeTela >= TEMPO_APAGAR_TELA)) {
      apagarTela();
    }

    if (telaAcesa) {
      telaRelogio(&t);
      mostrarHora(t);
    }

    verificarDisparoAlarme(t);
    delay(200);

  } else if (estadoAlarme == ALARME_TOCANDO) {
    acordarTela();
    server.handleClient();

    if (!tampaAberta()) {
      // Tampa fechada: zera contagem de abertura e checa limite de 5 min
      inicioTampaAberta = 0;
      if (!tampaJaFechou) {
        tampaJaFechou = true;
        dicaTampa(false);
      }
      if (millis() - inicioAlarme >= TEMPO_LIMITE_ALARME) {
        registrarLog(LOG_PERDIDO, nomeAlarmeAtual, horaAlarmeAtual, minAlarmeAtual, agora);
        logPendenteAtual = true;
        estadoAlarme = ALARME_SILENCIADO;
        atualizarTituloAlarme(true);
      } else {
        bipe(300);
        delay(200);
      }
    } else if (!tampaJaFechou) {
      // Alarme disparou com tampa ja aberta: checa limite de 5 min
      if (millis() - inicioAlarme >= TEMPO_LIMITE_ALARME) {
        registrarLog(LOG_PERDIDO, nomeAlarmeAtual, horaAlarmeAtual, minAlarmeAtual, agora);
        logPendenteAtual = true;
        estadoAlarme = ALARME_SILENCIADO;
        atualizarTituloAlarme(true);
      } else {
        bipe(300);
        delay(200);
      }
    } else {
      // Tampa aberta apos estar fechada: silencia e conta 5 segundos
      if (inicioTampaAberta == 0) {
        inicioTampaAberta = millis();
      } else if (millis() - inicioTampaAberta >= TEMPO_TAMPA_ABERTA) {
        registrarLog(LOG_TOMADO, nomeAlarmeAtual, horaAlarmeAtual, minAlarmeAtual, agora);
        estadoAlarme = ALARME_INATIVO;
        inicioTampaAberta = 0;
        acordarTela();
        telaRelogio(&t);
        mostrarHora(t);
      }
      delay(50);
    }

  } else if (estadoAlarme == ALARME_SILENCIADO) {
    // Passou de 5 min: sem som, tela pendente sempre acesa, aguardando abrir a tampa
    acordarTela();
    verificarDisparoAlarme(t);
    if (estadoAlarme != ALARME_SILENCIADO) return;

    if (!tampaAberta()) {
      if (!tampaJaFechou) {
        tampaJaFechou = true;
        dicaTampa(false);
      }
    } else if (tampaJaFechou) {
      estadoAlarme = ALARME_CONFIRMACAO;
      telaConfirmacao(nomeAlarmeAtual);
    }
    delay(50);

  } else if (estadoAlarme == ALARME_CONFIRMACAO) {
    // Pergunta "Tomou o remedio?" aguardando BOTAO1 (Nao) ou BOTAO2 (Sim)
    acordarTela();
    if (digitalRead(BOTAO2) == LOW) {
      delay(50);
      while (digitalRead(BOTAO2) == LOW) {
        server.handleClient();
        delay(20);
      }
      if (logPendenteAtual && logs[0].status == LOG_PERDIDO) {
        logs[0].status = LOG_ATRASADO;
        logs[0].timestamp = (uint32_t)time(nullptr);
        salvarLogs();
      } else {
        registrarLog(LOG_ATRASADO, nomeAlarmeAtual, horaAlarmeAtual, minAlarmeAtual, time(nullptr));
      }
      logPendenteAtual = false;
      estadoAlarme = ALARME_INATIVO;
      acordarTela();
      telaRelogio(&t);
      mostrarHora(t);
    } else if (digitalRead(BOTAO1) == LOW) {
      delay(50);
      while (digitalRead(BOTAO1) == LOW) {
        server.handleClient();
        delay(20);
      }
      // Negou: mantem como perdido no log e volta para a tela pendente
      estadoAlarme = ALARME_SILENCIADO;
      tampaJaFechou = !tampaAberta();
      telaAtual = TELA_NENHUMA;
      telaAlarme(nomeAlarmeAtual, !tampaJaFechou, true);
    }
    delay(50);
  }
}
