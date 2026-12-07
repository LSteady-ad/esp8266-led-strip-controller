/**
 * @file link.ino
 * @brief LAND_LED 灯光控制系统 - 联控（跨灯联动）模块
 *
 * 功能：
 *  - 本灯状态一变化，就按配置把"变化"转发给最多 LINK_MAX_TARGETS 个目标灯；
 *  - 每个目标灯单独填 IP、单独勾选要转发哪些控制类型；
 *  - 触发源（HTTP / MQTT / 红外）可分别勾选；
 *  - 转发时机可选「立即」或「等单色渐入动画播完」；
 *  - 等待期间又来了新变化：旧的请求立即发出去，新的重新等自己的动画结束。
 *
 * 实现要点：
 *  1. 防环：转发请求一律带 linkfrom=1，收到带 linkfrom 的请求不再转发
 *     → 两台灯互配对方也只会单跳，不会无限循环。
 *  2. 非阻塞：HTTP 请求由 linkTick() 在 loop() 里一步步推进
 *     （连接 → 写请求 → 等状态行 → 断开），绝不在 AsyncWebServer 回调里做阻塞网络操作，
 *     灯效不会被转发卡住。
 *  3. 目标灯的 /control 有一批分支处理完就 return（ledcount / 外设开关），
 *     所以这些类型各发一条请求，不跟主请求混在一起 —— 混了后半截永远执行不到。
 */

#include "config.h"

// ============================================================
// 全局状态
// ============================================================

LinkConfig linkConfig;   ///< 联控配置（EEPROM 加载）

/**
 * @brief 一条待转发快照。
 *
 * 入队时就把"要转发的那一刻的状态"整份抄下来，而不是发送时才读全局变量 ——
 * 这样等待动画期间连按几下，每一条都保留它自己那一刻的值，不会都被最后一条覆盖。
 */
struct LinkSnap {
  char     mode[16];                 ///< 模式名
  uint8_t  r, g, b;                  ///< 单色颜色
  uint8_t  bright;                   ///< 亮度百分比（0~100）
  uint8_t  speed;                    ///< 动效速度（1~100）
  uint8_t  types;                    ///< 本次变化的类型掩码（LINK_TYPE_*）
  uint8_t  timerActive;              ///< 定时关闭是否激活
  uint16_t timerSec;                 ///< 定时剩余秒数（未激活为 0）
  uint16_t ledCount;                 ///< 灯珠数量
  uint8_t  periph;                   ///< 外设开关位：bit0=DHT11 bit1=红外 bit2=巴法云
  uint8_t  ramp[MUSIC_RAMP_STOPS][3];///< 音乐色标各档颜色
  uint8_t  base[3];                  ///< 音乐底色
};

/** 待转发队列（按到期时间发送，先进的先发） */
static LinkSnap qSnap[LINK_QUEUE_LEN];
static uint32_t qDue[LINK_QUEUE_LEN];
static bool     qUsed[LINK_QUEUE_LEN];
static bool     qWaitAnim[LINK_QUEUE_LEN];   ///< 这条要等单色渐入动画播完再发
static uint8_t  qCount = 0;

/** 单色渐入动画的等待基准（由 solid_cut 通知，动画播完时被主动清掉） */
static bool     animActive = false;
static uint32_t animEndAt  = 0;

/**
 * 跨任务交接区。
 *
 * /control 和 /link 都在 ESPAsyncWebServer 的 TCP 任务里执行，而转发队列只在
 * loop() 里操作。直接在 TCP 任务里改队列会跟 loop 抢数据；在 TCP 任务里调
 * hongwai()（内部有 delay 闪烁）还会把正在返回的 HTTP 响应卡住。
 * 所以两边都只"登记"，真正干活一律留到 loop() 里。
 */
static volatile uint8_t  pendHttpTypes = 0;   ///< /control 待转发的类型
static volatile bool     pendStop      = false; ///< /control 要求清空待发队列（关了总开关）
static volatile bool     injIrReady    = false; ///< 有待注入的红外码
static volatile uint32_t injIrCode     = 0;
static char              injMsgBuf[80];       ///< 有待注入的 MQTT 消息原文
static volatile bool     injMsgReady   = false;

// ============================================================
// EEPROM 读写
// ============================================================

/** @brief 联控配置恢复默认值（5 个目标位默认全选类型、IP 留空）。 */
static void linkConfigDefaults() {
  memset(&linkConfig, 0, sizeof(linkConfig));
  linkConfig.magic   = LINK_CONFIG_MAGIC;
  linkConfig.enabled = 0;                // 默认关闭：没配就不影响任何人
  linkConfig.timing  = LINK_TIMING_NOW;  // 默认立即转发
  linkConfig.trigger = LINK_TRIG_ALL;    // 三种触发源默认全勾
  for (uint8_t i = 0; i < LINK_MAX_TARGETS; i++) {
    linkConfig.targets[i].ip[0]    = '\0';
    linkConfig.targets[i].types    = LINK_TYPE_UI_MASK;  // 只同步屏幕上看得见的 6 类
    linkConfig.targets[i].enabled  = 0;                  // 分开关默认"关"（不同步）
  }
}

/**
 * @brief 从 EEPROM 加载联控配置；魔数不符（空白 Flash / 旧固件）则写默认值。
 */
void loadLinkConfig() {
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.get(LINK_CONFIG_EEPROM_ADDR, linkConfig);
  EEPROM.end();

  if (linkConfig.magic != LINK_CONFIG_MAGIC) {
    linkConfigDefaults();
    saveLinkConfig();
    DEBUG_PRINTLN("[联控] 配置区首次初始化（总开关关闭，各目标位默认全选）");
    return;
  }

  // 防御：脏数据一律纠正回来，避免出现"总开关开、却没有任何触发源"这种死状态
  if (linkConfig.timing > LINK_TIMING_WAIT) linkConfig.timing = LINK_TIMING_NOW;
  linkConfig.trigger &= LINK_TRIG_ALL;
  for (uint8_t i = 0; i < LINK_MAX_TARGETS; i++) {
    linkConfig.targets[i].ip[sizeof(linkConfig.targets[i].ip) - 1] = '\0';
    // 旧固件可能存着灯珠数/外设开关那两位 —— 这两类是各灯自己的设置，一律抹掉
    linkConfig.targets[i].types &= LINK_TYPE_UI_MASK;
    if (linkConfig.targets[i].enabled > 1) linkConfig.targets[i].enabled = 0;
  }

  DEBUG_PRINT("[联控] 总开关: ");
  DEBUG_PRINT(linkConfig.enabled ? "开" : "关");
  DEBUG_PRINT("  时机: ");
  DEBUG_PRINT(linkConfig.timing == LINK_TIMING_WAIT ? "等动画结束" : "立即");
  DEBUG_PRINT("  触发源掩码: ");
  DEBUG_PRINTLN(linkConfig.trigger);
}

/**
 * @brief 将联控配置写入 EEPROM，并回读 memcmp 校验（跟 saveMqttConfig 一个套路）。
 */
bool saveLinkConfig() {
  // 强制补齐终止符，防止超长/脏数据导致越界读取
  for (uint8_t i = 0; i < LINK_MAX_TARGETS; i++) {
    linkConfig.targets[i].ip[sizeof(linkConfig.targets[i].ip) - 1] = '\0';
    linkConfig.targets[i].types &= LINK_TYPE_UI_MASK;
    linkConfig.targets[i].enabled  = (linkConfig.targets[i].enabled ? 1 : 0);
  }
  linkConfig.magic    = LINK_CONFIG_MAGIC;
  linkConfig.reserved = 0;
  linkConfig.pad[0]   = 0;
  linkConfig.pad[1]   = 0;

  EEPROM.begin(EEPROM_SIZE);
  EEPROM.put(LINK_CONFIG_EEPROM_ADDR, linkConfig);
  bool okCommit = EEPROM.commit();
  EEPROM.end();

  LinkConfig verify;
  EEPROM.begin(EEPROM_SIZE);
  EEPROM.get(LINK_CONFIG_EEPROM_ADDR, verify);
  EEPROM.end();

  bool okVerify = (memcmp(&verify, &linkConfig, sizeof(LinkConfig)) == 0);

  DEBUG_PRINT("[联控] 保存: commit=");
  DEBUG_PRINT(okCommit ? "OK" : "FAIL");
  DEBUG_PRINT(" 回读校验=");
  DEBUG_PRINTLN(okVerify ? "OK" : "FAIL");
  return okCommit && okVerify;
}

// ============================================================
// 动画等待基准
// ============================================================

/** @brief 记录本次单色渐入动画的起止时刻（由 solid_cut 在动画真正开始时调用）。 */
void linkSetAnimAnchor(uint32_t startMs, uint32_t durMs) {
  animActive = true;
  animEndAt  = startMs + durMs;
}

/**
 * @brief 动画结束 / 被跳过（由 solid_cut 调用）。
 *
 * 除了清标志，还要把所有"在等动画"的排队请求放行 —— 动画播完了就该发。
 */
void linkCancelAnimAnchor() {
  animActive = false;
  uint32_t now = millis();
  for (uint8_t i = 0; i < LINK_QUEUE_LEN; i++) {
    if (!qUsed[i] || !qWaitAnim[i]) continue;
    qWaitAnim[i] = false;
    qDue[i]      = now;
  }
}

/** @brief 当前是否有单色渐入动画正在播（按 millis 判，防溢出）。 */
static bool linkAnimRunning() {
  if (!animActive) return false;
  if ((int32_t)(millis() - animEndAt) >= 0) {   // 已经播完，自动失效
    animActive = false;
    return false;
  }
  return true;
}

/**
 * @brief 按当前速度/灯珠数预估单色渐入动画时长（毫秒）—— 兜底用的到期时间。
 *
 * 正常情况下动画播完时 solid_cut 会调 linkCancelAnimAnchor() 立即放行；
 * 这里是防止"动画因故没跑起来"（比如中途切了别的模式）导致转发永远卡在队列里。
 *
 * 与 loop() 里 solid_cut 的调用节奏同一套公式：
 *   每帧间隔 = map(effectSpeed,1,100,1500,minDelay) / num_leds，全程约 num_leds 帧。
 */
static uint32_t linkAnimDurationEstimate() {
  int minDelay = (solidAnimMode == "fade") ? 120 : 300;
  uint16_t n   = (num_leds > 0) ? num_leds : 1;
  uint32_t iv  = (uint32_t)map(effectSpeed, 1, 100, 1500, minDelay) / n;
  uint32_t d   = iv * n;
  if (d < 50) d = 50;
  return d;
}

// ============================================================
// 状态快照
// ============================================================

/** @brief 内部亮度 1~255 → /control 用的 0~100 百分比（转发前必须换算）。 */
uint8_t linkBrightnessPercent() {
  return (uint8_t)(((uint32_t)brightness * 100UL) / 255UL);
}

/** @brief 把当前生效状态整份抄进快照。 */
static void linkCapture(LinkSnap& s, uint8_t types) {
  memset(&s, 0, sizeof(s));
  strncpy(s.mode, currentMode.c_str(), sizeof(s.mode) - 1);
  s.mode[sizeof(s.mode) - 1] = '\0';
  s.r = solidColor.r;
  s.g = solidColor.g;
  s.b = solidColor.b;
  s.bright = linkBrightnessPercent();
  s.speed  = (uint8_t)((effectSpeed < 1) ? 1 : (effectSpeed > 100 ? 100 : effectSpeed));
  s.types  = types;

  if (timerActive) {
    long rem = (long)((timerEndTime - millis()) / 1000UL);
    if (rem < 0) rem = 0;
    if (rem > 65535) rem = 65535;
    s.timerSec    = (uint16_t)rem;
    s.timerActive = 1;
  }

  for (uint8_t i = 0; i < MUSIC_RAMP_STOPS; i++) {
    s.ramp[i][0] = musicRampColor[i].r;
    s.ramp[i][1] = musicRampColor[i].g;
    s.ramp[i][2] = musicRampColor[i].b;
  }
  s.base[0] = musicBaseColor.r;
  s.base[1] = musicBaseColor.g;
  s.base[2] = musicBaseColor.b;

  s.ledCount = num_leds;
  if (dhtEnabled)         s.periph |= 0x01;
  if (irEnabled)          s.periph |= 0x02;
  if (mqttConfig.enabled) s.periph |= 0x04;
}

/** @brief 有没有"IP 填了、分开关没关、且勾了这类变化"的目标灯（没有就完全不排队）。 */
static bool linkHasReceiver(uint8_t types) {
  for (uint8_t i = 0; i < LINK_MAX_TARGETS; i++) {
    if (linkConfig.targets[i].ip[0] == '\0') continue;
    if (!linkConfig.targets[i].enabled) continue;  // 分开关默认关着 = 这一位不执行
    if (linkConfig.targets[i].types & types) return true;
  }
  return false;
}

// ============================================================
// 发送任务（非阻塞状态机）
// ============================================================

/** 一条快照拆出的请求种类：0=主请求 1=灯珠数 2=DHT11 3=红外 4=巴法云 */
#define LINK_REQ_MAX 5

/**
 * @brief 发送任务的全部可变状态（打包成一份，便于"队列满时临时借用"）。
 */
struct LinkJobState {
  LinkSnap  snap;
  uint8_t   kind[LINK_REQ_MAX];
  uint8_t   count, req, tgt, step;
  uint32_t  t0;
  char      ip[16];
  char      path[256];
};

static WiFiClient  jobCli;                 ///< 当前请求用的连接（非阻塞主路径）
static WiFiClient  blockCli;               ///< 队列满时同步发送专用的连接（与主路径互不干扰）
static bool        jobActive = false;      ///< 是否有发送任务在进行
static LinkJobState job;                   ///< 当前任务状态

/**
 * @brief 按请求种类生成 /control 路径。返回 false = 该请求没有内容（跳过）。
 *
 * @param mask 本次实际要带的类型（= 快照变化类型 ∩ 目标灯自己的勾选）
 */
static bool linkJobPath(const LinkSnap& s, uint8_t kind, uint8_t mask, char* out, size_t n) {
  if (kind == 1) {
    snprintf(out, n, "/control?linkfrom=1&ledcount=%u", (unsigned)s.ledCount);
    return true;
  }
  if (kind == 2) {
    snprintf(out, n, "/control?linkfrom=1&dhtenable=%u", (s.periph & 0x01) ? 1u : 0u);
    return true;
  }
  if (kind == 3) {
    snprintf(out, n, "/control?linkfrom=1&irenable=%u", (s.periph & 0x02) ? 1u : 0u);
    return true;
  }
  if (kind == 4) {
    snprintf(out, n, "/control?linkfrom=1&mqttenable=%u", (s.periph & 0x04) ? 1u : 0u);
    return true;
  }

  // ---- 主请求：模式 / 颜色 / 亮度 / 速度 / 定时 / 色标与底色 ----
  String p = "/control?linkfrom=1";
  bool any = false;

  if (mask & LINK_TYPE_MODE) {
    p += "&mode=";
    p += s.mode;
    any = true;
  }
  if (mask & LINK_TYPE_COLOR) {
    char h[9];
    snprintf(h, sizeof(h), "%02X%02X%02X", s.r, s.g, s.b);
    p += "&color=";
    p += h;
    any = true;
  }
  if (mask & LINK_TYPE_BRIGHTNESS) {
    p += "&brightness=";
    p += String(s.bright);
    any = true;
  }
  if (mask & LINK_TYPE_SPEED) {
    p += "&speed=";
    p += String(s.speed);
    any = true;
  }
  if (mask & LINK_TYPE_TIMER) {
    p += "&timer=";
    p += String(s.timerActive ? s.timerSec : 0);
    any = true;
  }
  if (mask & LINK_TYPE_MUSIC) {
    p += "&musicolor=";
    for (uint8_t i = 0; i < MUSIC_RAMP_STOPS; i++) {
      char h[9];
      snprintf(h, sizeof(h), "%02X%02X%02X", s.ramp[i][0], s.ramp[i][1], s.ramp[i][2]);
      if (i) p += ',';
      p += h;
    }
    char b[9];
    snprintf(b, sizeof(b), "%02X%02X%02X", s.base[0], s.base[1], s.base[2]);
    p += "&musicbase=";
    p += b;
    any = true;
  }

  if (!any || p.length() >= n) return false;
  strncpy(out, p.c_str(), n - 1);
  out[n - 1] = '\0';
  return true;
}

/**
 * @brief 当前请求种类对某个目标灯来说，实际要带的类型（与其勾选求交）。
 *
 * 分开关关着 → 直接返回 0，这条请求就跳过该灯（一处管住，
 * 主请求和附加请求都走这里，不会出现"关了还在发"）。
 */
static uint8_t linkTargetMask(const LinkSnap& s, uint8_t kind, const LinkTarget& t) {
  if (!t.enabled) return 0;
  switch (kind) {
    case 0:  return (uint8_t)(s.types & t.types);              // 主请求
    case 1:  return (t.types & LINK_TYPE_LEDCOUNT) ? LINK_TYPE_LEDCOUNT : 0;
    default: return (t.types & LINK_TYPE_PERIPH)   ? LINK_TYPE_PERIPH   : 0;
  }
}

/** @brief 组装一份发送任务（主请求 + 需要的附加请求）。 */
static void linkJobBegin(LinkJobState& j, const LinkSnap& s) {
  memset(&j, 0, sizeof(j));
  j.snap = s;

  uint8_t k = 0;
  j.kind[k++] = 0;                                           // 主请求
  // 灯珠数 / 外设开关不参与同步（linkTrigger 入口已把那两位掩掉，这里正常走不到）
  if (s.types & LINK_TYPE_LEDCOUNT) j.kind[k++] = 1;         // 灯珠数
  if (s.types & LINK_TYPE_PERIPH) {                          // 三个外设开关各发一条
    j.kind[k++] = 2;
    j.kind[k++] = 3;
    j.kind[k++] = 4;
  }
  j.count = k;
}

/**
 * @brief 推进一份发送任务一小步（不阻塞），返回 true = 还有活没干完。
 *
 * 状态机：step 0 建立连接并写请求 → step 1 等状态行（或超时）→ 断开 → 下一个目标/请求。
 * 每次调用最多只做一次 connect 或一次"收尾"。
 *
 * @param c 用哪条连接发（主路径用 jobCli，队列满时的同步发送用 blockCli，
 *          两条连接互不干扰 —— 否则会打断 loop 里正在推进的那条请求）。
 */
static bool linkJobStep(LinkJobState& j, WiFiClient& c) {
  while (j.req < j.count) {
    uint8_t kind = j.kind[j.req];

    // 找下一个"有 IP、分开关没关、且这个请求确实有它要的内容"的目标灯
    while (j.tgt < LINK_MAX_TARGETS
           && (linkConfig.targets[j.tgt].ip[0] == '\0'
               || linkTargetMask(j.snap, kind, linkConfig.targets[j.tgt]) == 0)) {
      j.tgt++;
    }
    if (j.tgt >= LINK_MAX_TARGETS) {   // 本请求的目标都发完了
      j.req++;
      j.tgt  = 0;
      j.step = 0;
      continue;
    }

    // 每个目标灯都有自己的勾选，所以路径要按它单独生成
    if (!linkJobPath(j.snap, kind, linkTargetMask(j.snap, kind, linkConfig.targets[j.tgt]),
                     j.path, sizeof(j.path))) {
      j.tgt++;      // 这条请求对它没有内容
      j.step = 0;
      continue;
    }

    if (j.step == 1) {
      // ---- 收尾：读掉状态行（有就读，没有就等超时）----
      if (!c.available() && c.connected()
          && (millis() - j.t0) < LINK_CONNECT_TIMEOUT_MS) {
        return true;   // 响应还没到，下一轮再看
      }
      if (c.available()) c.readStringUntil('\n');

      DEBUG_PRINT("[联控] → ");
      DEBUG_PRINT(j.ip);
      DEBUG_PRINTLN(j.path);

      c.stop();     // 一条请求发完了
      j.tgt++;
      j.step = 0;
      return true;
    }

    // ---- step 0：建立连接并发出请求 ----
    strncpy(j.ip, linkConfig.targets[j.tgt].ip, sizeof(j.ip) - 1);
    j.ip[sizeof(j.ip) - 1] = '\0';

    IPAddress addr;
    if (!addr.fromString(j.ip)) {
      DEBUG_PRINT("[联控] IP 无效，跳过: ");
      DEBUG_PRINTLN(j.ip);
      j.tgt++;
      j.step = 0;
      continue;
    }

    c.setTimeout(LINK_CONNECT_TIMEOUT_MS);
    c.setNoDelay(true);
    if (!c.connect(addr, 80)) {
      DEBUG_PRINT("[联控] 连接失败: ");
      DEBUG_PRINTLN(j.ip);
      c.stop();
      j.tgt++;
      j.step = 0;
      continue;
    }

    c.print("GET ");
    c.print(j.path);
    c.print(" HTTP/1.1\r\nHost: ");
    c.print(j.ip);
    c.print("\r\nUser-Agent: LAND_LED\r\nConnection: close\r\n\r\n");

    j.t0   = millis();
    j.step = 1;
    return true;    // 让出 CPU，下一轮再收响应
  }

  c.stop();
  return false;     // 全部发完
}

/**
 * @brief 阻塞版：把一条快照的所有请求一口气发完。
 *
 * 正常路径完全不阻塞；只有队列真满（连按超过 LINK_QUEUE_LEN 下且动画很长）时，
 * 为腾出位置才会卡一小会儿把最早那条发掉 —— 宁可卡，也不丢请求。
 * 用独立的连接与任务副本，不会打乱 loop 里正在推进的那条。
 */
static void linkSendBlocking(const LinkSnap& s) {
  LinkJobState j;
  linkJobBegin(j, s);
  for (uint8_t guard = 0; guard < 64; guard++) {
    if (!linkJobStep(j, blockCli)) return;
    if (j.step == 1) {   // 等状态行，最多一个连接超时
      unsigned long t0 = millis();
      while (j.step == 1 && (millis() - t0) < LINK_CONNECT_TIMEOUT_MS) {
        if (blockCli.available() || !blockCli.connected()) break;
        delay(1);
      }
    }
  }
  blockCli.stop();
}

// ============================================================
// 对外接口
// ============================================================

/**
 * @brief 本灯状态变了 → 按配置登记一次转发。
 *
 * @param source LINK_TRIG_HTTP / LINK_TRIG_MQTT / LINK_TRIG_IR
 * @param types  本次变化的类型掩码（LINK_TYPE_* 的组合）
 */
void linkTrigger(int source, uint8_t types) {
  // 灯珠数量 / 外设开关是每台灯自己的设置，不参与同步：
  // 不管调用方送什么掩码（包括 EEPROM 里的旧数据），入口处一律只留屏幕上那 6 类。
  types &= LINK_TYPE_UI_MASK;
  if (!linkConfig.enabled) return;
  if ((linkConfig.trigger & (uint8_t)source) == 0) return;
  if (types == 0) return;
  if (!linkHasReceiver(types)) return;

  const uint32_t now = millis();

  // 单色渐入动画：等它播完再转发（时长由动效速度决定）。
  // 此刻 solid_cut 还没跑到（它在 loop 里），所以先按"当前模式 + 动画模式"预判
  // 这次会不会播动画；真正的完成时刻由 solid_cut 调 linkSetAnimAnchor/
  // linkCancelAnimAnchor 通知，比按速度估算更准。
  bool solidish    = (currentMode == "solid" || currentMode == "off");
  bool willAnimate = solidish && (solidAnimMode != "none")
                     && ((types & (LINK_TYPE_MODE | LINK_TYPE_COLOR)) != 0);
  bool waitAnim    = (linkConfig.timing == LINK_TIMING_WAIT) && willAnimate;

  // 需求 4：等待期间又来新变化 → 旧的那条立刻发出去（不能丢），新的重新等自己的动画。
  // 旧条目只要此刻还"没轮上发"（不管它在等动画还是刚等完），都一并放行。
  for (uint8_t i = 0; i < LINK_QUEUE_LEN; i++) {
    if (!qUsed[i]) continue;
    if ((int32_t)(qDue[i] - now) > 0) {
      qDue[i]      = now;
      qWaitAnim[i] = false;
    }
  }

  // 找一个空槽（先进先出）
  int slot = -1;
  for (uint8_t i = 0; i < LINK_QUEUE_LEN; i++) {
    if (!qUsed[i]) { slot = i; break; }
  }
  if (slot < 0) {
    // 队列满（正常使用几乎不会发生）：真正发掉最早那条，腾出位置 —— 旧请求一条都不能丢
    DEBUG_PRINTLN("[联控] 队列已满，先发出最早的一条");
    int oldest = -1;
    for (uint8_t i = 0; i < LINK_QUEUE_LEN; i++) {
      if (!qUsed[i]) continue;
      if (oldest < 0 || (int32_t)(qDue[i] - qDue[oldest]) < 0) oldest = (int)i;
    }
    if (oldest >= 0) {
      LinkSnap tmp = qSnap[oldest];
      qUsed[oldest] = false;
      qCount--;
      linkSendBlocking(tmp);   // 同步发掉，保证顺序与"不丢"
    }
    slot = oldest;
  }
  if (slot < 0) return;   // 理论上不会发生

  linkCapture(qSnap[slot], types);
  qWaitAnim[slot] = waitAnim;
  // 等动画的条目先挂一个兜底到期时刻；动画真的播完时会由 linkCancelAnimAnchor() 提前放行
  qDue[slot]      = waitAnim ? (now + linkAnimDurationEstimate() + 200) : now;
  qUsed[slot]     = true;
  qCount++;

  DEBUG_PRINT("[联控] 入队: 来源=");
  DEBUG_PRINT(source);
  DEBUG_PRINT(" 类型=");
  DEBUG_PRINT(types);
  DEBUG_PRINT(" 等动画=");
  DEBUG_PRINTLN(waitAnim ? "是" : "否");
}

/** @brief 清空待发队列（关总开关 / 停用时调用）。 */
void linkDeleteAllPending() {
  for (uint8_t i = 0; i < LINK_QUEUE_LEN; i++) {
    qUsed[i]     = false;
    qWaitAnim[i] = false;
  }
  qCount           = 0;
  animActive       = false;
  pendHttpTypes    = 0;
  injIrReady       = false;
  injMsgReady      = false;
  jobCli.stop();
  blockCli.stop();
  jobActive = false;
}

// ============================================================
// 跨任务登记（HTTP 回调里只登记，真正执行在 loop）
// ============================================================

/** @brief 登记"HTTP 触发了一次变化"，等 loop 里统一转发。 */
void linkQueueHttp(uint8_t types) {
  pendHttpTypes |= types;
}

/** @brief 登记"清空待发队列"（/control 里关掉联控总开关时用）。 */
void linkQueueStop() {
  pendStop = true;
}

/** @brief 登记一条待注入的红外码（/link?ir=），loop 里调 hongwai() 执行。 */
void linkQueueIrInject(uint32_t code) {
  injIrCode  = code;
  injIrReady = true;
}

/** @brief 登记一条待注入的 MQTT 消息原文（/link?msg=），loop 里走 callback() 执行。 */
void linkQueueMsgInject(const char* msg) {
  if (!msg) return;
  strncpy(injMsgBuf, msg, sizeof(injMsgBuf) - 1);
  injMsgBuf[sizeof(injMsgBuf) - 1] = '\0';
  injMsgReady = true;
}

/**
 * @brief 处理登记区（loop 里调用一次）。
 *
 * 先注入再转发：注入本身也会经红外 / MQTT 触发源入队，
 * 这样 /link 注入后的行为跟"真的收到"完全一致。
 */
static void linkDrainPending() {
  if (injIrReady) {
    injIrReady = false;
    DEBUG_PRINT("[联控注入] 执行红外码: ");
    DEBUG_PRINTLN(injIrCode);
    hongwai(injIrCode);
  }
  if (injMsgReady) {
    injMsgReady = false;
    DEBUG_PRINT("[联控注入] 执行 MQTT: ");
    DEBUG_PRINTLN(injMsgBuf);
    // 复用真实的 MQTT 处理路径（含"上一次接收内容"记录与联控触发）
    callback((char*)mqttConfig.topic, (byte*)injMsgBuf, (unsigned int)strlen(injMsgBuf));
  }
  if (pendHttpTypes) {
    uint8_t t = pendHttpTypes;
    pendHttpTypes = 0;
    linkTrigger(LINK_TRIG_HTTP, t);
  }
}

/**
 * @brief 联控轮询（loop 里调用）：先推进正在发的请求，再取一条到期的排队请求。
 *
 * 同一时刻只发一条 HTTP，每条只占一次 loop 的一小步，灯效不会被卡住。
 */
void linkTick() {
  // 0) 先把 /link 注入与 /control 登记的转发处理掉（都在 loop 里做，跨任务安全）：
  //    /control 与 /link 都在 AsyncTCP 任务里，只登记、不干活。
  linkDrainPending();

  if (pendStop) {           // 总开关刚被关掉：把没发完的一并作废
    pendStop = false;
    linkDeleteAllPending();
  }

  if (!linkConfig.enabled) {
    if (qCount || jobActive) linkDeleteAllPending();
    return;
  }

  // 动画还在播：所有"等动画"的条目都顶到动画预计结束时刻（真正的放行靠 linkCancelAnimAnchor）
  bool animNow = linkAnimRunning();
  for (uint8_t i = 0; i < LINK_QUEUE_LEN; i++) {
    if (qUsed[i] && qWaitAnim[i] && animNow) qDue[i] = animEndAt + 100;
  }

  if (jobActive) {                             // 1) 正在发的这条推进一小步
    if (!linkJobStep(job, jobCli)) jobActive = false;
    return;
  }

  if (qCount == 0) return;                     // 2) 队列空
  if (WiFi.status() != WL_CONNECTED) return;   // 断网时先留着，连上再发

  int pick = -1;
  for (uint8_t i = 0; i < LINK_QUEUE_LEN; i++) {
    if (!qUsed[i]) continue;
    // 只有"动画确实还在播"才压住；动画结束（纸面上超时也算）就放行，
    // 避免某个等待条目因为动画没跑起来而永远卡在队列里
    if (qWaitAnim[i] && animNow) continue;
    if ((int32_t)(millis() - qDue[i]) < 0) continue;   // 还没到点
    if (pick < 0 || (int32_t)(qDue[i] - qDue[pick]) < 0) pick = (int)i;
  }
  if (pick < 0) return;

  LinkSnap s = qSnap[pick];
  qUsed[pick] = false;
  if (qCount) qCount--;

  linkJobBegin(job, s);
  jobActive = true;
  if (!linkJobStep(job, jobCli)) jobActive = false;
}
