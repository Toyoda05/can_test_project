#include "main.hpp"
#include "fdcan.h"
#include "stm32g4xx_hal.h"
#include <stdio.h>
#include <string.h>

// ============================================================
//  外部変数 (CubeMX生成)
// ============================================================
extern UART_HandleTypeDef huart2;

// ============================================================
//  定数
// ============================================================
static constexpr uint32_t CAN_TX_ID = 0x100;   // 送信用 Standard ID
static constexpr uint32_t SEND_INTERVAL = 500; // 送信間隔 [ms]

// ============================================================
//  グローバル変数
// ============================================================
static FDCAN_TxHeaderTypeDef txHeader;
static uint8_t txData[8];
static uint8_t rxData[8];
static volatile bool rxFlag = false;
static FDCAN_RxHeaderTypeDef rxHeader;
static uint32_t txCounter = 0;

// ============================================================
//  LED (LD2 = PB8 on NUCLEO-G431KB)
// ============================================================
static void LED_Init() {
  __HAL_RCC_GPIOB_CLK_ENABLE();
  GPIO_InitTypeDef gpio = {};
  gpio.Pin = GPIO_PIN_8;
  gpio.Mode = GPIO_MODE_OUTPUT_PP;
  gpio.Pull = GPIO_NOPULL;
  gpio.Speed = GPIO_SPEED_FREQ_LOW;
  HAL_GPIO_Init(GPIOB, &gpio);
}

static void LED_Toggle() { HAL_GPIO_TogglePin(GPIOB, GPIO_PIN_8); }

static void LED_On() { HAL_GPIO_WritePin(GPIOB, GPIO_PIN_8, GPIO_PIN_SET); }

static void LED_Off() { HAL_GPIO_WritePin(GPIOB, GPIO_PIN_8, GPIO_PIN_RESET); }

// ============================================================
//  UART printf 用ヘルパー
// ============================================================
static void uart_print(const char *msg) {
  HAL_UART_Transmit(&huart2, reinterpret_cast<const uint8_t *>(msg),
                    static_cast<uint16_t>(strlen(msg)), 100);
}

// ============================================================
//  FDCAN エラー診断
// ============================================================
static void FDCAN_PrintStatus() {
  FDCAN_ProtocolStatusTypeDef protocolStatus;
  HAL_FDCAN_GetProtocolStatus(&hfdcan1, &protocolStatus);

  FDCAN_ErrorCountersTypeDef errorCounters;
  HAL_FDCAN_GetErrorCounters(&hfdcan1, &errorCounters);

  char buf[128];

  // バス状態
  const char *busState = "Unknown";
  if (protocolStatus.BusOff) {
    busState = "BUS-OFF";
  } else if (protocolStatus.ErrorPassive) {
    busState = "Error Passive";
  } else {
    busState = "Error Active (OK)";
  }

  // 最終エラーコード
  const char *lastErr = "None";
  switch (protocolStatus.LastErrorCode) {
  case 0:
    lastErr = "None";
    break;
  case 1:
    lastErr = "Stuff Error";
    break;
  case 2:
    lastErr = "Form Error";
    break;
  case 3:
    lastErr = "ACK Error";
    break;
  case 4:
    lastErr = "Bit1 Error";
    break;
  case 5:
    lastErr = "Bit0 Error";
    break;
  case 6:
    lastErr = "CRC Error";
    break;
  case 7:
    lastErr = "No Change";
    break;
  }

  snprintf(buf, sizeof(buf), "[DIAG] Bus=%s  LastErr=%s  TEC=%lu  REC=%lu\r\n",
           busState, lastErr,
           static_cast<unsigned long>(errorCounters.TxErrorCnt),
           static_cast<unsigned long>(errorCounters.RxErrorCnt));
  uart_print(buf);

  // エラーカウンタ
  uint32_t errFlags = HAL_FDCAN_GetError(&hfdcan1);
  if (errFlags != 0) {
    snprintf(buf, sizeof(buf), "[DIAG] ErrorFlags=0x%08lX\r\n",
             static_cast<unsigned long>(errFlags));
    uart_print(buf);
  }
}

// ============================================================
//  FDCAN 初期設定
// ============================================================
static bool FDCAN_Setup() {
  // --- FDCAN を再初期化: タイミング改善 + GPIO速度変更 ---
  HAL_FDCAN_DeInit(&hfdcan1);

  // GPIO速度を HIGH に変更 (CubeMX デフォルトは LOW)
  {
    GPIO_InitTypeDef gpio = {};
    gpio.Pin = GPIO_PIN_11 | GPIO_PIN_12;
    gpio.Mode = GPIO_MODE_AF_PP;
    gpio.Pull = GPIO_NOPULL;
    gpio.Speed = GPIO_SPEED_FREQ_HIGH; // LOW → HIGH に変更
    gpio.Alternate = GPIO_AF9_FDCAN1;
    HAL_GPIO_Init(GPIOA, &gpio);
  }

  // タイミング変更: 500kbps, SJW=4
  // 170MHz / (17 * (1+15+4)) = 170MHz / (17*20) = 500kbps
  hfdcan1.Init.NominalPrescaler = 17;
  hfdcan1.Init.NominalTimeSeg1 = 15;
  hfdcan1.Init.NominalTimeSeg2 = 4;
  hfdcan1.Init.NominalSyncJumpWidth = 4;

#ifdef LOOPBACK_TEST
  hfdcan1.Init.Mode = FDCAN_MODE_EXTERNAL_LOOPBACK;
#else
  hfdcan1.Init.Mode = FDCAN_MODE_NORMAL;
#endif

  if (HAL_FDCAN_Init(&hfdcan1) != HAL_OK) {
    uart_print("ERR: FDCAN re-init failed\r\n");
    return false;
  }

  {
    char buf[80];
    snprintf(buf, sizeof(buf), "FDCAN: 500kbps, SJW=4, GPIO=HIGH, Mode=%s\r\n",
#ifdef LOOPBACK_TEST
             "EXTERNAL_LOOPBACK"
#else
             "NORMAL"
#endif
    );
    uart_print(buf);
  }

  // --- フィルタ設定: 全 Standard ID を受信 ---
  FDCAN_FilterTypeDef filter = {};
  filter.IdType = FDCAN_STANDARD_ID;
  filter.FilterIndex = 0;
  filter.FilterType = FDCAN_FILTER_MASK;
  filter.FilterConfig = FDCAN_FILTER_TO_RXFIFO0;
  filter.FilterID1 = 0x000; // ID
  filter.FilterID2 = 0x000; // Mask (0 = don't care → 全ID受信)
  if (HAL_FDCAN_ConfigFilter(&hfdcan1, &filter) != HAL_OK) {
    uart_print("ERR: Filter config failed\r\n");
    return false;
  }

  // グローバルフィルタ: 非マッチフレームは拒否
  if (HAL_FDCAN_ConfigGlobalFilter(&hfdcan1, FDCAN_REJECT, FDCAN_REJECT,
                                   FDCAN_REJECT_REMOTE,
                                   FDCAN_REJECT_REMOTE) != HAL_OK) {
    uart_print("ERR: Global filter config failed\r\n");
    return false;
  }

  // --- 受信割り込み有効化 (RXFIFO0) ---
  if (HAL_FDCAN_ActivateNotification(&hfdcan1, FDCAN_IT_RX_FIFO0_NEW_MESSAGE,
                                     0) != HAL_OK) {
    uart_print("ERR: Notification activation failed\r\n");
    return false;
  }

  // --- FDCAN Start ---
  if (HAL_FDCAN_Start(&hfdcan1) != HAL_OK) {
    uart_print("ERR: FDCAN start failed\r\n");
    return false;
  }

  // --- 送信ヘッダ初期化 ---
  txHeader.Identifier = CAN_TX_ID;
  txHeader.IdType = FDCAN_STANDARD_ID;
  txHeader.TxFrameType = FDCAN_DATA_FRAME;
  txHeader.DataLength = FDCAN_DLC_BYTES_8;
  txHeader.ErrorStateIndicator = FDCAN_ESI_ACTIVE;
  txHeader.BitRateSwitch = FDCAN_BRS_OFF;
  txHeader.FDFormat = FDCAN_CLASSIC_CAN;
  txHeader.TxEventFifoControl = FDCAN_NO_TX_EVENTS;
  txHeader.MessageMarker = 0;

  return true;
}

// ============================================================
//  受信コールバック (割り込みコンテキスト)
// ============================================================
extern "C" void HAL_FDCAN_RxFifo0Callback(FDCAN_HandleTypeDef *hfdcan,
                                          uint32_t RxFifo0ITs) {
  if (RxFifo0ITs & FDCAN_IT_RX_FIFO0_NEW_MESSAGE) {
    if (HAL_FDCAN_GetRxMessage(hfdcan, FDCAN_RX_FIFO0, &rxHeader, rxData) ==
        HAL_OK) {
      rxFlag = true;
      LED_Toggle();
    }
  }
}

// ============================================================
//  setup / loop
// ============================================================
void setup() {
  LED_Init();

  // 起動時 LED を一瞬点灯してリセット確認
  LED_On();
  HAL_Delay(200);
  LED_Off();

  // 起動メッセージ
#ifdef LOOPBACK_TEST
  uart_print("\r\n=== CAN TEST: GPIO DIAGNOSTIC + LOOPBACK ===\r\n");

  // ---- GPIO 診断: PA11(RX) / PA12(TX) のレベルを直接読み取り ----
  // FDCAN初期化前に、ピンの物理的な接続状態を確認する
  uart_print("[GPIO TEST] Reading PA11/PA12 as GPIO inputs...\r\n");
  {
    // PA11, PA12 を一時的に GPIO Input に設定
    GPIO_InitTypeDef gpioTest = {};
    gpioTest.Pin = GPIO_PIN_11 | GPIO_PIN_12;
    gpioTest.Mode = GPIO_MODE_INPUT;
    gpioTest.Pull = GPIO_NOPULL;
    HAL_GPIO_Init(GPIOA, &gpioTest);

    HAL_Delay(10);

    GPIO_PinState pa11 = HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_11);
    GPIO_PinState pa12 = HAL_GPIO_ReadPin(GPIOA, GPIO_PIN_12);

    char buf[80];
    snprintf(buf, sizeof(buf), "[GPIO TEST] PA11(RX)=%s  PA12(TX)=%s\r\n",
             pa11 == GPIO_PIN_SET ? "HIGH" : "LOW",
             pa12 == GPIO_PIN_SET ? "HIGH" : "LOW");
    uart_print(buf);

    // PA11 の期待値:
    //   トランシーバ RXD 接続済み + バスアイドル → HIGH (レセシブ)
    //   未接続 → 不定 (通常 LOW)
    if (pa11 == GPIO_PIN_SET) {
      uart_print(
          "[GPIO TEST] PA11=HIGH → RXD接続OK (バスアイドル=レセシブ)\r\n");
    } else {
      uart_print("[GPIO TEST] PA11=LOW → RXDが未接続 or "
                 "トランシーバ異常の可能性!\r\n");
    }
  }

  // PA11/PA12 をデフォルトに戻す(FDCAN初期化で再設定される)
  HAL_GPIO_DeInit(GPIOA, GPIO_PIN_11 | GPIO_PIN_12);

  // FDCANを再初期化(MspInit内でAF9に再設定される)
  HAL_FDCAN_DeInit(&hfdcan1);
  MX_FDCAN1_Init();

#elif defined(BOARD_SENDER)
  uart_print("\r\n=== CAN TEST: SENDER ===\r\n");
#else
  uart_print("\r\n=== CAN TEST: RECEIVER ===\r\n");
#endif

  if (FDCAN_Setup()) {
    uart_print("FDCAN initialized OK\r\n");
  } else {
    uart_print("FDCAN init FAILED!\r\n");
    while (1) {
      LED_Toggle();
      HAL_Delay(100); // 高速点滅 = エラー表示
    }
  }
}

void loop() {
  static uint32_t lastDiagTime = 0;

#ifdef LOOPBACK_TEST
  // ---- ループバックテスト ----
  txData[0] = static_cast<uint8_t>(txCounter & 0xFF);
  txData[1] = static_cast<uint8_t>((txCounter >> 8) & 0xFF);
  txData[2] = 0xAA;
  txData[3] = 0xBB;
  txData[4] = 0xCC;
  txData[5] = 0xDD;
  txData[6] = 0xEE;
  txData[7] = 0xFF;

  HAL_StatusTypeDef result =
      HAL_FDCAN_AddMessageToTxFifoQ(&hfdcan1, &txHeader, txData);
  if (result == HAL_OK) {
    char buf[64];
    snprintf(buf, sizeof(buf), "LOOPBACK TX: counter=%lu\r\n",
             static_cast<unsigned long>(txCounter));
    uart_print(buf);
    txCounter++;
  } else {
    uart_print("LOOPBACK TX FAILED!\r\n");
  }

  // 受信チェック (ループバックなのですぐ届くはず)
  HAL_Delay(10);
  if (rxFlag) {
    rxFlag = false;
    char buf[80];
    snprintf(buf, sizeof(buf),
             "LOOPBACK RX OK: ID=0x%03lX  data=[%02X %02X %02X %02X %02X %02X "
             "%02X %02X]\r\n",
             static_cast<unsigned long>(rxHeader.Identifier), rxData[0],
             rxData[1], rxData[2], rxData[3], rxData[4], rxData[5], rxData[6],
             rxData[7]);
    uart_print(buf);
    LED_On(); // 成功 → LED点灯
  } else {
    uart_print("LOOPBACK RX: NO DATA!\r\n");
    LED_Off();
  }

  FDCAN_PrintStatus();
  HAL_Delay(1000);

#elif defined(BOARD_SENDER)
  // ---- 送信側 ----
  txData[0] = static_cast<uint8_t>(txCounter & 0xFF);
  txData[1] = static_cast<uint8_t>((txCounter >> 8) & 0xFF);
  txData[2] = static_cast<uint8_t>((txCounter >> 16) & 0xFF);
  txData[3] = static_cast<uint8_t>((txCounter >> 24) & 0xFF);
  txData[4] = 0xAA;
  txData[5] = 0xBB;
  txData[6] = 0xCC;
  txData[7] = 0xDD;

  HAL_StatusTypeDef result =
      HAL_FDCAN_AddMessageToTxFifoQ(&hfdcan1, &txHeader, txData);
  if (result == HAL_OK) {
    char buf[64];
    snprintf(buf, sizeof(buf), "TX OK: counter=%lu\r\n",
             static_cast<unsigned long>(txCounter));
    uart_print(buf);
    LED_Toggle();
    txCounter++;
  } else {
    uart_print("TX FAILED!\r\n");
  }

  // 1秒ごとにバス状態を診断出力
  if (HAL_GetTick() - lastDiagTime >= 1000) {
    lastDiagTime = HAL_GetTick();
    FDCAN_PrintStatus();
  }

  HAL_Delay(SEND_INTERVAL);

#else
  // ---- 受信側 ----
  if (rxFlag) {
    rxFlag = false;

    uint32_t recvCounter = static_cast<uint32_t>(rxData[0]) |
                           (static_cast<uint32_t>(rxData[1]) << 8) |
                           (static_cast<uint32_t>(rxData[2]) << 16) |
                           (static_cast<uint32_t>(rxData[3]) << 24);

    char buf[80];
    snprintf(buf, sizeof(buf),
             "RX: ID=0x%03lX  counter=%lu  data=[%02X %02X %02X %02X %02X %02X "
             "%02X %02X]\r\n",
             static_cast<unsigned long>(rxHeader.Identifier),
             static_cast<unsigned long>(recvCounter), rxData[0], rxData[1],
             rxData[2], rxData[3], rxData[4], rxData[5], rxData[6], rxData[7]);
    uart_print(buf);
  }

  // 2秒ごとにバス状態を診断出力
  if (HAL_GetTick() - lastDiagTime >= 2000) {
    lastDiagTime = HAL_GetTick();
    FDCAN_PrintStatus();
  }
#endif
}