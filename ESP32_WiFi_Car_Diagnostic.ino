// ESP32-S3-DevKitC-1 + L298N | Arduino-ESP32 Core 2.0.14
// Diagnostic copy: FIRST TEST WITH L298N, motors and battery COMPLETELY DISCONNECTED.
// Default: ultra-low PWM test; verify power/voltage/current before connecting motors.
#include <WiFi.h>
#include <WebServer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/queue.h>
#include <driver/gpio.h>
#include <stdarg.h>
#include <atomic>
#include <stdio.h>

const char *SSID = "ESP32_CAR";
const char *PASSWORD = "CarTest826";
WebServer server(80);

// Change ONLY after the relevant electrical and mechanical tests pass.
constexpr int MAX_PWM =200;       // 10.2%; subsequent candidates: 51, 64, 89
constexpr int TURN_PWM =180;     // 7.8%; subsequent candidates: <= MAX_PWM
constexpr int PWM_FREQ = 1000;
constexpr int PWM_BITS = 8;
constexpr int RAMP_STEP = 2;
constexpr uint32_t RAMP_MS = 50;
constexpr uint32_t REVERSE_MS = 300;
constexpr uint32_t TIMEOUT_MS = 500;

// Optional isolated boot test: drives all six GPIO HIGH/LOW, then halts.
// NEVER enable when connected to L298N.
constexpr bool GPIO_TEST_ONLY = false;
// Optional jumper test, ONLY with L298N disconnected:
// GPIO4 -> GPIO10, GPIO9 -> GPIO11 (receivers must be unused).
constexpr bool PWM_LOOPBACK_TEST = false;

constexpr bool ENABLE_LEFT = true;  // false: disable this side for single-motor test
constexpr bool ENABLE_RIGHT = true;
constexpr bool LEFT_REVERSE = false;
constexpr bool RIGHT_REVERSE = true; // adjust after wheel direction check

struct Motor {
  int en, a, b, channel;
  bool reversed, enabled;
  int current = 0;
  uint32_t holdStart = 0;
  bool holding = false;
  Motor(int enPin, int aPin, int bPin, int ch, bool rev, bool enabledMotor)
    : en(enPin), a(aPin), b(bPin), channel(ch),
      reversed(rev), enabled(enabledMotor) {}
};

Motor left(4, 5, 6, 0, LEFT_REVERSE, ENABLE_LEFT);
Motor right(9, 7, 8, 1, RIGHT_REVERSE, ENABLE_RIGHT);

struct Command {
  int leftPWM, rightPWM;
  uint32_t timestamp;
  uint32_t id;
};

QueueHandle_t commandQueue = nullptr;
bool ready = false;
uint32_t nextId = 0; // accessed only by setup()/loop() HTTP callbacks

// Log via a separate queue. The motor task does NOT wait for Serial output.
// Logs can be lost if the queue fills, but motor control continues.
struct TraceLine { char text[160]; };
QueueHandle_t traceQueue = nullptr;
std::atomic<uint32_t> droppedLogs{0};

void trace(uint32_t id, const char *stage, const char *fmt, ...) {
  if (!traceQueue) return;
  TraceLine line{};
  int n = snprintf(line.text, sizeof(line.text), "[%lu ms][#%lu][%s] ",
                   (unsigned long)millis(), (unsigned long)id, stage);
  if (n < 0 || n >= (int)sizeof(line.text)) return;
  va_list args;
  va_start(args, fmt);
  vsnprintf(line.text + n, sizeof(line.text) - n, fmt, args);
  va_end(args);
  if (xQueueSend(traceQueue, &line, 0) != pdPASS) ++droppedLogs;
}

void drainTrace() {
  TraceLine line;
  for (int i=0; i<8 && xQueueReceive(traceQueue, &line, 0)==pdTRUE; ++i)
    Serial.println(line.text);
  uint32_t lost = droppedLogs.exchange(0);
  if (lost) Serial.printf("[WARN] %lu diagnostic lines dropped\n",
                          (unsigned long)lost);
}

bool testGPIO() {
  bool ok = true;
  for (int p : {4,5,6,7,8,9}) {
    gpio_num_t gpio = (gpio_num_t)p;
    bool configured = gpio_set_direction(gpio, GPIO_MODE_INPUT_OUTPUT)==ESP_OK;
    if (!configured) {
      Serial.printf("[SELF GPIO%d] CONFIG FAIL\n", p);
      ok=false;
      continue;
    }
    gpio_set_level(gpio,0); delay(10);
    int a=gpio_get_level(gpio);
    gpio_set_level(gpio,1); delay(10);
    int b=gpio_get_level(gpio);
    gpio_set_level(gpio,0);
    bool pass = a==0 && b==1;
    Serial.printf("[SELF GPIO%d] LOW=%d HIGH=%d %s\n",p,a,b,pass?"PASS":"FAIL");
    ok &= pass;
  }
  return ok;
}

// Expected direction levels and duty, independently read back by verifyOutput().
struct OutputCheck {
  uint32_t id;
  int targetL, targetR, valueL, valueR;
  bool holdL, holdR;
  bool timedOut;
};

void verifyOutput(const OutputCheck &c); // explicit prototype for Arduino preprocessor
void verifyOutput(const OutputCheck &c) {
  int l = left.enabled ? (left.reversed ? -c.valueL : c.valueL) : 0;
  int r = right.enabled ? (right.reversed ? -c.valueR : c.valueR) : 0;
  int expected[] = {l>0,l<0,r>0,r<0};
  int actual[] = {gpio_get_level(GPIO_NUM_5),gpio_get_level(GPIO_NUM_6),
                  gpio_get_level(GPIO_NUM_7),gpio_get_level(GPIO_NUM_8)};
  bool gpioOK = true;
  for (int i=0;i<4;++i) gpioOK &= (actual[i]==expected[i]);
  trace(c.id,"06 GPIO","IN1..4 exp=%d%d%d%d read=%d%d%d%d %s",
        expected[0],expected[1],expected[2],expected[3],
        actual[0],actual[1],actual[2],actual[3],gpioOK?"PASS":"FAIL");
  // Core 2.x uses LEDC channel, not GPIO. Read after at least one PWM period.
  unsigned a=ledcRead(left.channel), b=ledcRead(right.channel);
  bool pwmOK = a==(unsigned)abs(l) && b==(unsigned)abs(r);
  trace(c.id,"07 PWM REG","ENA GPIO4 exp=%d read=%u | ENB GPIO9 exp=%d read=%u | %s",
        abs(l),a,abs(r),b,pwmOK?"PASS":"FAIL");
}

// Optional physical loopback (rough measurement, not a voltage test).
void checkPWM() {
  unsigned long ah=pulseIn(10,HIGH,3000), al=pulseIn(10,LOW,3000);
  unsigned long bh=pulseIn(11,HIGH,3000), bl=pulseIn(11,LOW,3000);
  Serial.printf("[08 PWM LOOPBACK] GPIO4 H=%lu L=%lu us | GPIO9 H=%lu L=%lu us\n",
                ah,al,bh,bl);
  if (!ah || !al || !bh || !bl)
    Serial.println("[08] No complete pulse on at least one pin (normal at 0 duty).");
}

// Only motor task accesses motor output after setup.
void writeMotor(Motor &m, int value) {
  value = constrain(value, -MAX_PWM, MAX_PWM);
  if (!m.enabled) value = 0;
  int out = m.reversed ? -value : value;
  if (out == 0) {
    ledcWrite(m.channel, 0);
    digitalWrite(m.a, LOW);
    digitalWrite(m.b, LOW);
  } else {
    digitalWrite(m.a, out > 0 ? HIGH : LOW);
    digitalWrite(m.b, out > 0 ? LOW : HIGH);
    ledcWrite(m.channel, abs(out));
  }
}

void stopMotor(Motor &m, uint32_t now) {
  if (m.current != 0) {
    m.holding = true;
    m.holdStart = now;
  }
  m.current = 0;
  writeMotor(m, 0);
}

void updateMotor(Motor &m, int target, uint32_t now) {
  if (!m.enabled) target = 0;
  if (target == 0) {
    stopMotor(m, now);
    return;
  }
  if (m.holding) {
    if (uint32_t(now - m.holdStart) < REVERSE_MS) return;
    m.holding = false;
  }
  bool reversing = (m.current > 0 && target < 0) ||
                   (m.current < 0 && target > 0);
  int goal = reversing ? 0 : target;
  if (m.current < goal) m.current = min(m.current + RAMP_STEP, goal);
  else if (m.current > goal) m.current = max(m.current - RAMP_STEP, goal);
  writeMotor(m, m.current);
  if (reversing && m.current == 0) {
    m.holding = true;
    m.holdStart = now;
  }
}

// This task checks the timeout independently of the HTTP request handler.
void motorTask(void *) {
  Command cmd{0, 0, millis(), 0};
  uint32_t lastRamp = millis();
  bool timedOut=false, pendingCheck=false, haveSnapshot=false;
  OutputCheck last{};
  for (;;) {
    // Read back after the previous task iteration, allowing PWM to settle.
    if (pendingCheck) {
      verifyOutput(last);
      pendingCheck=false;
    }
    Command next;
    if (xQueueReceive(commandQueue, &next, 0) == pdTRUE) {
      if (cmd.id && next.id != cmd.id+1)
        trace(next.id,"04 DEQUEUE","INFO skipped IDs (latest-only queue or rejected request)");
      cmd = next;
      timedOut=false;
      trace(cmd.id,"04 DEQUEUE","PASS L=%d R=%d age=%lu ms",cmd.leftPWM,cmd.rightPWM,
            (unsigned long)(millis()-cmd.timestamp));
    }
    uint32_t now = millis();
    if (uint32_t(now - cmd.timestamp) >= TIMEOUT_MS) {
      if (!timedOut && (cmd.leftPWM || cmd.rightPWM))
        trace(cmd.id,"05 SAFETY","TIMEOUT -> targets 0,0");
      timedOut=true;
      cmd.leftPWM = cmd.rightPWM = 0;
    }
    if (cmd.leftPWM == 0) stopMotor(left, now);
    if (cmd.rightPWM == 0) stopMotor(right, now);
    if (uint32_t(now - lastRamp) >= RAMP_MS) {
      lastRamp = now;
      updateMotor(left, cmd.leftPWM, now);
      updateMotor(right, cmd.rightPWM, now);
    }
    OutputCheck snapshot{cmd.id,cmd.leftPWM,cmd.rightPWM,left.current,right.current,
                         left.holding,right.holding,timedOut};
    if (!haveSnapshot || last.id!=snapshot.id ||
        last.targetL!=snapshot.targetL || last.targetR!=snapshot.targetR ||
        last.valueL!=snapshot.valueL || last.valueR!=snapshot.valueR ||
        last.holdL!=snapshot.holdL || last.holdR!=snapshot.holdR ||
        last.timedOut!=snapshot.timedOut) {
      last=snapshot;
      haveSnapshot=true;
      bool controlOK = abs(left.current)<=MAX_PWM && abs(right.current)<=MAX_PWM &&
                       (!left.holding || left.current==0) && (!right.holding || right.current==0) &&
                       ((left.enabled && cmd.leftPWM!=0) || left.current==0) &&
                       ((right.enabled && cmd.rightPWM!=0) || right.current==0);
      trace(cmd.id,"05 CONTROL","L tgt=%d out=%d hold=%d | R tgt=%d out=%d hold=%d | %s%s",
            cmd.leftPWM,left.current,left.holding,cmd.rightPWM,right.current,right.holding,
            controlOK?"PASS":"FAIL", timedOut?" TIMEOUT":"");
      pendingCheck=true;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

bool publish(int l, int r, uint32_t id) {
  if (!ready || !commandQueue) {
    trace(id,"03 QUEUE","FAIL not ready");
    return false;
  }
  Command c{l,r,millis(),id};
  bool ok=xQueueOverwrite(commandQueue,&c)==pdPASS;
  trace(id,"03 QUEUE","%s L=%d R=%d",ok?"PASS":"FAIL",l,r);
  return ok;
}

void stopAll(const char *reason) {
  uint32_t id=++nextId;
  trace(id,"SYSTEM","STOP %s",reason);
  publish(0,0,id);
}

const char PAGE[] PROGMEM = R"HTML(
<!doctype html>
<html lang="zh-Hant">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>ESP32 RC Car</title>
<style>
*{box-sizing:border-box}body{margin:0;background:#edf3f7;color:#172b3a;font:16px system-ui,sans-serif;text-align:center}
main{max-width:410px;margin:20px auto;padding:22px;background:white;border-radius:18px}
h1{font-size:24px;margin:5px 0 16px}.pad{display:grid;grid-template-columns:repeat(3,1fr);gap:9px;max-width:315px;margin:20px auto}
button{height:74px;border:0;border-radius:12px;color:#fff;background:#176385;font-size:26px;touch-action:none;user-select:none}
button:active{background:#0d435e}#stop{background:#b62d36;font-size:19px}input{width:95%}#status{font-weight:700}p{color:#526575}
</style>
</head>
<body><main>
<h1>ESP32 遙控小車</h1><p id="status">STOP</p>
<div class="pad"><span></span><button data-dir="F">↑</button><span></span>
<button data-dir="L">←</button><button id="stop">STOP</button><button data-dir="R">→</button>
<span></span><button data-dir="B">↓</button><span></span></div>
<label for="speed">速度設定：<b id="value">50</b>%</label>
<input id="speed" type="range" min="0" max="100" value="50">
<p>按住方向鍵才移動，放開停止。100% 代表韌體限制內的最大 PWM。</p>
</main>
<script>
let dir="S", speed=50, pointer=null, busy=false, pending=false;
const statusEl=document.querySelector("#status");
const slider=document.querySelector("#speed");
const names={F:"前進",B:"後退",L:"左轉",R:"右轉",S:"STOP"};
async function send(){
  if(busy){pending=true;return;}
  busy=true; pending=false;
  const d=dir, s=speed, ctl=new AbortController();
  const t=setTimeout(()=>ctl.abort(),250);
  try{
    const r=await fetch("/cmd?dir="+d+"&speed="+s,
      {method:"POST",cache:"no-store",signal:ctl.signal});
    if(!r.ok)throw Error("command");
    if(dir===d)statusEl.textContent=names[d];
  }catch(e){
    dir="S";pointer=null;
    statusEl.textContent="連線異常，等待車端逾時停止";
  }finally{
    clearTimeout(t);busy=false;
    if(pending)send();
  }
}
function stop(){
  dir="S";pointer=null;statusEl.textContent="STOP 指令";send();
}
document.querySelectorAll("[data-dir]").forEach(b=>{
  b.addEventListener("pointerdown",e=>{
    e.preventDefault();if(pointer!==null)return;
    pointer=e.pointerId;b.setPointerCapture(pointer);dir=b.dataset.dir;send();
  });
  const release=e=>{if(pointer===e.pointerId)stop();};
  for(const event of ["pointerup","pointercancel","lostpointercapture"])
    b.addEventListener(event,release);
});
document.querySelector("#stop").addEventListener("pointerdown",e=>{e.preventDefault();stop();});
slider.addEventListener("input",()=>{
  speed=Number(slider.value);document.querySelector("#value").textContent=speed;
  if(dir!=="S")send();
});
setInterval(()=>{if(dir!=="S")send();},100);
window.addEventListener("blur",stop);
window.addEventListener("pagehide",stop);
document.addEventListener("visibilitychange",()=>{if(document.hidden)stop();});
</script></body></html>
)HTML";

void handleCommand() {
  uint32_t id=++nextId;
  String d=server.arg("dir"), s=server.arg("speed");
  trace(id,"01 HTTP","PASS POST /cmd dir=%.12s speed=%.12s",d.c_str(),s.c_str());
  if (!server.hasArg("dir") || !server.hasArg("speed")) {
    trace(id,"02 PARSE","FAIL missing argument -> STOP");
    publish(0,0,id);
    server.send(400,"text/plain","Missing argument"); return;
  }
  bool valid=s.length()>0 && s.length()<=3;
  for (unsigned i=0; i<s.length(); ++i) if (!isDigit(s[i])) valid=false;
  int percent=s.toInt();
  if (!valid || percent<0 || percent>100 ||
      d.length()!=1 || String("FBLRS").indexOf(d[0])<0) {
    trace(id,"02 PARSE","FAIL invalid command -> STOP");
    publish(0,0,id);
    server.send(400,"text/plain","Invalid command"); return;
  }
  int p=map(percent,0,100,0,MAX_PWM);
  int q=map(percent,0,100,0,min(TURN_PWM,MAX_PWM));
  int l=0,r=0;
  switch(d[0]) {
    case 'F': l=p;  r=p;  break;
    case 'B': l=-p; r=-p; break;
    case 'L': l=q;  r=-q; break;
    case 'R': l=-q; r=q;  break;
    default: break;
}
  trace(id,"02 PARSE/MAP","PASS dir=%c speed=%d%% -> L=%d R=%d",d[0],percent,l,r);
  bool queued=publish(l,r,id);
  server.sendHeader("Cache-Control","no-store");
  server.send(queued?200:503,"text/plain",queued?"OK":"Queue unavailable");
}

void failSafe() {
  // Called only when no motor task has been started.
  ledcDetachPin(left.en); ledcDetachPin(right.en);
  for (int p : {4,5,6,7,8,9}) {pinMode(p,OUTPUT);digitalWrite(p,LOW);}
  Serial.println("[INIT] FAIL; motor outputs OFF");
  while(true) delay(1000);
}

void setup() {

  Serial.begin(115200);
  delay(1500);

  Serial.println("[BOOT] Program started");
  Serial.println("[INIT] Starting GPIO initialization");

  for (int p : {4,9,5,6,7,8}) {

    Serial.printf("[INIT] Configuring GPIO%d\n", p);

    pinMode(p, OUTPUT);
    digitalWrite(p, LOW);

    Serial.printf("[INIT] GPIO%d DONE\n", p);
  }

  Serial.println("[INIT] All GPIO initialized");
  Serial.println("\n[INIT] ESP32 WiFi Car Diagnostic / Core 2.0.14");
  if (GPIO_TEST_ONLY) {
    Serial.println("[SELF] Isolated GPIO test; no WiFi");
    bool ok=testGPIO();
    Serial.println(ok?"[SELF] ALL PASS":"[SELF] FAIL");
    while(true) delay(1000);
  }
  // Enable input readback only on direction pins, not on LEDC-routed EN pins.
  for (int p : {5,6,7,8}) {
    if (gpio_set_direction((gpio_num_t)p, GPIO_MODE_INPUT_OUTPUT)!=ESP_OK)
      failSafe();
  }
  double fL=ledcSetup(left.channel,PWM_FREQ,PWM_BITS);
  double fR=ledcSetup(right.channel,PWM_FREQ,PWM_BITS);
  Serial.printf("[INIT] LEDC left=%.1f Hz right=%.1f Hz\n",fL,fR);
  if (fL<=0 || fR<=0) failSafe();
  ledcWrite(left.channel,0); ledcWrite(right.channel,0);
  ledcAttachPin(left.en,left.channel); ledcAttachPin(right.en,right.channel);
  delay(3);
  if (ledcRead(left.channel)!=0 || ledcRead(right.channel)!=0) failSafe();
  if (PWM_LOOPBACK_TEST) {pinMode(10,INPUT_PULLDOWN);pinMode(11,INPUT_PULLDOWN);}
  traceQueue=xQueueCreate(40,sizeof(TraceLine));
  commandQueue=xQueueCreate(1,sizeof(Command));
  if (!traceQueue || !commandQueue) failSafe();
  Serial.println("[INIT] GPIO readback, PWM and queues initialized");
  if (xTaskCreate(motorTask,"motor",6144,nullptr,2,nullptr)!=pdPASS) failSafe();
  ready=true;
  stopAll("startup");

  WiFi.mode(WIFI_AP);
  if (!WiFi.softAP(SSID,PASSWORD,1,0,1)) {
    stopAll("AP failed"); Serial.println("[INIT] AP FAIL");
    while(true) {drainTrace(); delay(100);}
  }
  Serial.print("[INIT] AP IP: "); Serial.println(WiFi.softAPIP());
  server.on("/",HTTP_GET,[](){
    stopAll("page opened");
    server.sendHeader("Cache-Control","no-store");
    server.send_P(200,"text/html; charset=utf-8",PAGE);
  });
  server.on("/cmd",HTTP_POST,handleCommand);
  server.on("/favicon.ico",HTTP_GET,[]{server.send(204,"text/plain","");});
  server.onNotFound([](){stopAll("unknown HTTP route");server.send(404,"text/plain","Not found");});
  server.begin();
  Serial.println("[INIT] HTTP server ready. STOP.");
}

void loop() {
  // Log disconnect transitions once, avoiding a flood of repeated STOP logs.
  static bool wasConnected=false;
  bool connected=WiFi.softAPgetStationNum()>0;
  if (wasConnected && !connected) stopAll("WiFi station disconnected");
  if (connected && !wasConnected) Serial.println("[WIFI] Station connected");
  wasConnected=connected;
  server.handleClient();
  drainTrace();
  if (PWM_LOOPBACK_TEST) {
    static uint32_t lastCheck=0;
    if (uint32_t(millis()-lastCheck)>=1000) {
      lastCheck=millis();
      checkPWM();
    }
  }
  delay(1);
}
