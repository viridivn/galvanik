#include <Wire.h>
#include <U8g2lib.h>
#include <Adafruit_ADS1X15.h>
#include <Adafruit_MCP4725.h>
#include <avr/wdt.h>

// --- Configuration ---
#define ENCODER_DEBOUNCE_ENABLED 0 // Enable if using board revision prior to v1.1
#define DEBUG_LOGGING_ENABLED    0

#if DEBUG_LOGGING_ENABLED
  #define DEBUG_PRINT(x)   Serial.print(x)
  #define DEBUG_PRINTLN(x) Serial.println(x)
#else
  #define DEBUG_PRINT(x)
  #define DEBUG_PRINTLN(x)
#endif

// --- Hardware Pins ---
#define PIN_ENC_UL_CLK 2  // HW Interrupt
#define PIN_ENC_UL_DT  4
#define PIN_ENC_UL_SW  6

#define PIN_ENC_CUR_CLK 3 // HW Interrupt
#define PIN_ENC_CUR_DT  5
#define PIN_ENC_CUR_SW  7

#define PIN_PEDAL     8
#define PIN_BUZZER    9
#define PIN_PHOTOMOS  10

// --- Safety & Operating Constants ---
#define OVERCURRENT_LIMIT_MA  2.2f
#define CONTINUITY_TEST_MA    0.05f
#define CONTINUITY_TRIP_MA    0.02f 
#define DAC_MAX_VOLTAGE       5.0f  
#define R_SENSE_OHMS          1000.0f
// V-to-I converter circuit assumes 1 mA of current per 1 Volt from the DAC
#define DAC_MA_PER_VOLT       1.0f

#define RAMP_UP_DURATION_MS   250
#define RAMP_DOWN_NORM_MS     250
#define RAMP_DOWN_EARLY_MS    50
#define TREATMENT_MAX_MS      120000 // 2-minute safety cutoff
#define STUCK_PEDAL_MAX_MS    30000  // 30-second stuck pedal alarm
#define CONTROL_LOOP_HZ       100
#define DISPLAY_LOOP_HZ       10

// Display: SH1106 128x64 I2C (Address 0x3C). Use Page Mode (_1_) for interleaving.
U8G2_SH1106_128X64_NONAME_1_HW_I2C display(U8G2_R0, /* reset=*/ U8X8_PIN_NONE);

Adafruit_ADS1115 ads;
Adafruit_MCP4725 dac;

enum DeviceState {
  STATE_IDLE,
  STATE_CONTINUITY_CHECK,
  STATE_RAMP_UP,
  STATE_TREATMENT,
  STATE_RAMP_DOWN_EARLY,
  STATE_RAMP_DOWN_SUCCESS,
  STATE_SUCCESS_BEEP_WAIT,
  STATE_DONE,
  STATE_ERROR
};

volatile DeviceState currentState = STATE_IDLE;
const char* errorMessage = "";
bool isDisplayBusy = false;

// --- Target & Telemetry ---
volatile int16_t target_UL_int = 15;
volatile int16_t target_current_deci_mA = 5; // 5 = 0.5mA

float current_mA = 0.0f;
float accumulated_UL = 0.0f;
float active_dac_mA_setting = 0.0f;         

unsigned long lastControlLoopMicros = 0;
unsigned long lastDisplayLoopMillis = 0;
unsigned long phaseStartMillis = 0;
float rampStart_mA = 0.0f;
unsigned long idleStartTime = 0;
unsigned long continuityStartMillis = 0;
unsigned long lastValidAdcMicros = 0;
unsigned long treatmentStartMillis = 0;

volatile unsigned long last_enc_ul_micros = 0;
volatile unsigned long last_enc_cur_micros = 0;

void isr_encoder_ul() {
  if (currentState != STATE_IDLE) return; // Ignore changes during treatment or error
  unsigned long current_micros = micros();
#if ENCODER_DEBOUNCE_ENABLED
  if (current_micros - last_enc_ul_micros > 2000) { 
#endif
    int clk = digitalRead(PIN_ENC_UL_CLK);
    int dt = digitalRead(PIN_ENC_UL_DT);
    if (clk == dt) {
      target_UL_int += 1;
    } else {
      target_UL_int -= 1;
    }
    if (target_UL_int < 1) target_UL_int = 1;
    if (target_UL_int > 200) target_UL_int = 200;
    DEBUG_PRINT("ENC_UL: CLK=");
    DEBUG_PRINT(clk);
    DEBUG_PRINT(", DT=");
    DEBUG_PRINT(dt);
    DEBUG_PRINT(" -> Target UL: ");
    DEBUG_PRINTLN(target_UL_int);
    last_enc_ul_micros = current_micros;
#if ENCODER_DEBOUNCE_ENABLED
  }
#endif
}

void isr_encoder_current() {
  if (currentState != STATE_IDLE) return; // Ignore changes during treatment or error
  unsigned long current_micros = micros();
#if ENCODER_DEBOUNCE_ENABLED
  if (current_micros - last_enc_cur_micros > 2000) {
#endif
    int clk = digitalRead(PIN_ENC_CUR_CLK);
    int dt = digitalRead(PIN_ENC_CUR_DT);
    if (clk == dt) {
      target_current_deci_mA += 1;
    } else {
      target_current_deci_mA -= 1;
    }
    if (target_current_deci_mA < 1) target_current_deci_mA = 1;
    if (target_current_deci_mA > 20) target_current_deci_mA = 20;
    DEBUG_PRINT("ENC_CUR: CLK=");
    DEBUG_PRINT(clk);
    DEBUG_PRINT(", DT=");
    DEBUG_PRINT(dt);
    DEBUG_PRINT(" -> Target Current: ");
    DEBUG_PRINTLN(target_current_deci_mA);
    last_enc_cur_micros = current_micros;
#if ENCODER_DEBOUNCE_ENABLED
  }
#endif
}

void triggerEmergencyHalt(const char* reason) {
  wdt_disable(); // Stop WDT to allow error message to persist
  isDisplayBusy = false; // Reset display state to allow error rendering
  digitalWrite(PIN_PHOTOMOS, LOW);
  dac.setVoltage(0, false);
  active_dac_mA_setting = 0.0f;
  currentState = STATE_ERROR;
  errorMessage = reason;
  tone(PIN_BUZZER, 1000, 100); 
  tone(PIN_BUZZER, 1000, 100); 

  DEBUG_PRINT("HALT: ");
  DEBUG_PRINTLN(reason);
}

void setDACCurrent(float mA) {
  if (mA > OVERCURRENT_LIMIT_MA) {
    triggerEmergencyHalt("DAC_LIMIT_ERR");
    return;
  }
  
  if (mA < 0.0f) mA = 0.0f; 
  
  float requiredVoltage = mA / DAC_MA_PER_VOLT; 
  uint16_t dacValue = (uint16_t)((requiredVoltage / DAC_MAX_VOLTAGE) * 4095.0f);
  if (dacValue > 4095) dacValue = 4095;
  
  if (!dac.setVoltage(dacValue, false)) {
    triggerEmergencyHalt("DAC_I2C_ERR");
    return;
  }
  
  active_dac_mA_setting = mA;
}

float mapFloat(float x, float in_min, float in_max, float out_min, float out_max) {
  if (x <= in_min) return out_min;
  if (x >= in_max) return out_max;
  return (x - in_min) * (out_max - out_min) / (in_max - in_min) + out_min;
}

void setup() {
  wdt_enable(WDTO_500MS); // WDT on immediately for startup hang protection

#if DEBUG_LOGGING_ENABLED
  Serial.begin(115200);
#endif
  DEBUG_PRINTLN("FIRMWARE STARTUP...");

  pinMode(PIN_PHOTOMOS, OUTPUT);
  digitalWrite(PIN_PHOTOMOS, LOW); 
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);

  pinMode(PIN_PEDAL, INPUT_PULLUP);
  pinMode(PIN_ENC_UL_CLK, INPUT);
  pinMode(PIN_ENC_UL_DT, INPUT);
  pinMode(PIN_ENC_UL_SW, INPUT_PULLUP);
  pinMode(PIN_ENC_CUR_CLK, INPUT);
  pinMode(PIN_ENC_CUR_DT, INPUT);
  pinMode(PIN_ENC_CUR_SW, INPUT_PULLUP);

  attachInterrupt(digitalPinToInterrupt(PIN_ENC_UL_CLK), isr_encoder_ul, FALLING);
  attachInterrupt(digitalPinToInterrupt(PIN_ENC_CUR_CLK), isr_encoder_current, FALLING);

  display.begin();
  display.setContrast(255); // Max out the software contrast

  // Force the internal charge pump and pre-charge periods
  display.sendF("c", 0x8D); // Charge pump command
  display.sendF("c", 0x14); // Enable charge pump
  display.sendF("c", 0xD9); // Set pre-charge period
  display.sendF("c", 0xF1); // High-drive pre-charge

  Wire.begin();
  Wire.setClock(400000);
  Wire.setWireTimeout(25000, true); // 25ms timeout with hardware bus reset to recover from hangs
  
  wdt_reset(); // Pet WDT between I2C setup blocks
  
  if (!dac.begin(0x60)) { triggerEmergencyHalt("DAC_FAIL"); while(1) { wdt_disable(); } }
  dac.setVoltage(0, false);

  wdt_reset(); // Pet WDT again

  if (!ads.begin(0x48)) { triggerEmergencyHalt("ADC_FAIL"); while(1) { wdt_disable(); } }
  ads.setGain(GAIN_ONE); 
  ads.setDataRate(RATE_ADS1115_860SPS); // Minimize conversion time
  
  // Trigger first ADC read asynchronously to have data ready for the first control loop
  ads.startADCReading(ADS1X15_REG_CONFIG_MUX_DIFF_0_1, /*continuous=*/false); 
  lastValidAdcMicros = micros();

  idleStartTime = millis(); // Initialize to ensure 1s lockout on cold boot
  tone(PIN_BUZZER, 2000, 100);
  DEBUG_PRINTLN("READY.");
}

void loop() {
  wdt_reset();
  unsigned long currentMicros = micros();
  unsigned long currentMillis = millis();

  // 1. Control Loop (100Hz Priority)
  unsigned long deltaMicros = currentMicros - lastControlLoopMicros;
  if (deltaMicros >= (1000000UL / CONTROL_LOOP_HZ)) {
    float dtSeconds = (float)deltaMicros / 1000000.0f;
    lastControlLoopMicros = currentMicros;
    executeControlLoop(dtSeconds);
  }

  // 2. Asynchronous UI Update (Interleaved Page Mode)
  if (!isDisplayBusy && (currentMillis - lastDisplayLoopMillis >= (1000 / DISPLAY_LOOP_HZ))) {
    lastDisplayLoopMillis = currentMillis; // Always update timer to prevent lag accumulation
    // Only update UI if not in a critical ramping state for maximum smoothness
    if (currentState != STATE_RAMP_UP && currentState != STATE_RAMP_DOWN_EARLY && currentState != STATE_RAMP_DOWN_SUCCESS) {
      display.firstPage();
      isDisplayBusy = true; 
    }
  }

  if (isDisplayBusy) {
    renderUIContent();
    if (!display.nextPage()) isDisplayBusy = false; 
  }

  handleButtons();
}

void executeControlLoop(float dt) {
  if (currentState == STATE_ERROR) return; // Early exit prevents stuttering and I2C spam

  // Read ADC (Non-Blocking via getLastConversionResults)
  if (ads.conversionComplete()) {
    lastValidAdcMicros = micros();
    int16_t results = ads.getLastConversionResults();
    
    // computeVolts accounts for the current gain setting automatically, preventing future desyncs
    float voltage_mV = ads.computeVolts(results) * 1000.0f;
    current_mA = voltage_mV / R_SENSE_OHMS; // Corrected Math: 1000mV / 1000 Ohms = 1mA

    // Request next ADC conversion asynchronously for the next loop
    ads.startADCReading(ADS1X15_REG_CONFIG_MUX_DIFF_0_1, /*continuous=*/false);
  }

  // Critical Safety: Detect frozen/failed ADC hardware during active delivery
  if (currentState >= STATE_CONTINUITY_CHECK) {
    if (micros() - lastValidAdcMicros > 30000UL) {
      triggerEmergencyHalt("ADC_TIMEOUT");
      return;
    }
  }

  if (fabsf(current_mA) > OVERCURRENT_LIMIT_MA) {
    triggerEmergencyHalt("OVERCURRENT_TRIP");
    return;
  }

  // Atomic capture of UI-driven targets from integer conversions
  // target_mA is locked during ramp-up and ignored thereafter to prevent mid-treatment jumps
  noInterrupts();
  float safe_target_UL = (float)target_UL_int;
  float safe_target_mA = (float)target_current_deci_mA / 10.0f;
  interrupts();

  bool pedalPressed = (digitalRead(PIN_PEDAL) == LOW);
  unsigned long elapsedPhase = millis() - phaseStartMillis;

  switch (currentState) {
    case STATE_IDLE:
      if (pedalPressed && (millis() - idleStartTime >= 1000)) {
        DEBUG_PRINTLN("PEDAL PRESSED -> CONTINUITY CHECK");
        accumulated_UL = 0.0f; // Safety reset: Ensure dose starts at zero on new treatment
        digitalWrite(PIN_PHOTOMOS, HIGH);
        setDACCurrent(CONTINUITY_TEST_MA);
        continuityStartMillis = millis();
        lastValidAdcMicros = micros(); 
        currentState = STATE_CONTINUITY_CHECK;
      }
      break;

    case STATE_CONTINUITY_CHECK:
      if (!pedalPressed || (millis() - continuityStartMillis > 2000)) {
        DEBUG_PRINTLN("CONTINUITY FAILED -> IDLE");
        setDACCurrent(0);
        digitalWrite(PIN_PHOTOMOS, LOW);
        currentState = STATE_IDLE;
        idleStartTime = millis(); // Lockout before next attempt
      } else if (current_mA >= CONTINUITY_TRIP_MA) {
        DEBUG_PRINTLN("CONTINUITY OK -> RAMP UP");
        phaseStartMillis = millis();
        rampStart_mA = active_dac_mA_setting;
        currentState = STATE_RAMP_UP;
      }
      break;

    case STATE_RAMP_UP:
      if (!pedalPressed) {
        DEBUG_PRINTLN("ABORT DURING RAMP UP -> RAMP DOWN EARLY");
        phaseStartMillis = millis();
        rampStart_mA = active_dac_mA_setting;
        currentState = STATE_RAMP_DOWN_EARLY;
      } else if (elapsedPhase >= RAMP_UP_DURATION_MS) {
        DEBUG_PRINTLN("RAMP UP DONE -> TREATMENT");
        setDACCurrent(safe_target_mA);
        treatmentStartMillis = millis();
        currentState = STATE_TREATMENT;
      } else {
        float val = mapFloat(elapsedPhase, 0, RAMP_UP_DURATION_MS, rampStart_mA, safe_target_mA);
        setDACCurrent(val);
      }
      break;

    case STATE_TREATMENT:
      // Clinical Definition: 1 Unit of Lye (UL) is produced by 0.1 mA flowing for 1 second.
      // Therefore, the formula is: UL = mA * 10 * seconds.
      {
        float dose_mA = current_mA > 0.005f ? current_mA : 0.0f; // Dead-band floor for noise
        accumulated_UL += (dose_mA * dt * 10.0f);
      }

      if (millis() - treatmentStartMillis > TREATMENT_MAX_MS) {
        triggerEmergencyHalt("TREATMENT_TIMEOUT");
        return;
      }

      if (!pedalPressed) {
        DEBUG_PRINTLN("ABORT DURING TREATMENT -> RAMP DOWN EARLY");
        phaseStartMillis = millis();
        rampStart_mA = active_dac_mA_setting;
        currentState = STATE_RAMP_DOWN_EARLY;
      } else if (accumulated_UL >= safe_target_UL) {
        DEBUG_PRINTLN("DOSE REACHED -> RAMP DOWN SUCCESS");
        phaseStartMillis = millis();
        rampStart_mA = active_dac_mA_setting;
        currentState = STATE_RAMP_DOWN_SUCCESS;
      }
      break;

    case STATE_RAMP_DOWN_EARLY:
      if (elapsedPhase >= RAMP_DOWN_EARLY_MS) {
        DEBUG_PRINTLN("RAMP DOWN EARLY DONE -> IDLE");
        setDACCurrent(0);
        digitalWrite(PIN_PHOTOMOS, LOW);
        currentState = STATE_IDLE;
        idleStartTime = millis();
      } else {
        float val = mapFloat(elapsedPhase, 0, RAMP_DOWN_EARLY_MS, rampStart_mA, 0);
        setDACCurrent(val);
      }
      break;

    case STATE_RAMP_DOWN_SUCCESS:
      if (elapsedPhase >= RAMP_DOWN_NORM_MS) {
        DEBUG_PRINTLN("RAMP DOWN SUCCESS DONE -> BEEP WAIT");
        setDACCurrent(0);
        digitalWrite(PIN_PHOTOMOS, LOW);
        tone(PIN_BUZZER, 2000, 200);
        phaseStartMillis = millis();
        currentState = STATE_SUCCESS_BEEP_WAIT;
      } else {
        float val = mapFloat(elapsedPhase, 0, RAMP_DOWN_NORM_MS, rampStart_mA, 0);
        setDACCurrent(val);
      }
      break;

    case STATE_SUCCESS_BEEP_WAIT:
      if (millis() - phaseStartMillis >= 250) {
        tone(PIN_BUZZER, 2500, 300);
        phaseStartMillis = millis(); // Track duration of DONE state for stuck pedal check
        currentState = STATE_DONE;
      }
      break;

    case STATE_DONE:
      if (!pedalPressed) {
        DEBUG_PRINTLN("PEDAL RELEASED -> IDLE");
        currentState = STATE_IDLE;
        idleStartTime = millis();
      } else if (millis() - phaseStartMillis > STUCK_PEDAL_MAX_MS) {
        triggerEmergencyHalt("PEDAL_STUCK");
      }
      break;
    
    case STATE_ERROR:
      break;
  }
}

void renderUIContent() {
  noInterrupts();
  float d_target_UL = (float)target_UL_int;
  float d_target_mA = (float)target_current_deci_mA / 10.0f;
  interrupts();

  display.setFont(u8g2_font_helvB08_tr);
  if (currentState == STATE_ERROR) {
    display.drawStr(5, 20, "SYSTEM HALT");
    display.setCursor(5, 45); display.print(errorMessage);
    return;
  }

  display.drawStr(0, 10, "Target UL:");
  display.setCursor(65, 10); display.print(d_target_UL, 0);
  display.drawStr(0, 25, "Target mA:");
  display.setCursor(65, 25); display.print(d_target_mA, 1);
  display.drawLine(0, 32, 128, 32);

  display.drawStr(0, 45, "Live UL:");
  display.setCursor(55, 45); display.print(accumulated_UL, 1);
  display.drawStr(0, 60, "Live mA:");
  display.setCursor(55, 60); display.print(current_mA, 2);

  display.drawLine(100, 32, 100, 64);
  display.setCursor(105, 50);
  switch(currentState) {
    case STATE_IDLE: display.print("IDLE"); break;
    case STATE_TREATMENT: display.print("RUN"); break;
    case STATE_DONE: display.print("DONE"); break;
    default: display.print("BUSY"); break;
  }
}

void handleButtons() {
  static unsigned long lastBtnUL = 0;
  static unsigned long lastBtnCur = 0;
  unsigned long now = millis();

  if (digitalRead(PIN_ENC_UL_SW) == LOW) {
    if (now - lastBtnUL > 200) {
      DEBUG_PRINTLN("ENC_UL_SW pressed");
      if (currentState == STATE_ERROR) {
        currentState = STATE_IDLE;
        idleStartTime = millis();
        errorMessage = "";
        noTone(PIN_BUZZER);
      }
      lastBtnUL = now;
    }
  }
  
  if (currentState == STATE_IDLE && digitalRead(PIN_ENC_CUR_SW) == LOW) {
    if (now - lastBtnCur > 200) {
      DEBUG_PRINTLN("ENC_CUR_SW pressed");
      accumulated_UL = 0;
      lastBtnCur = now;
    }
  }
}