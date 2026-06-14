#define PIN_ENC_UL_CLK 2
#define PIN_ENC_UL_DT  4
#define PIN_ENC_UL_SW  6

#define PIN_ENC_CUR_CLK 3
#define PIN_ENC_CUR_DT  5
#define PIN_ENC_CUR_SW  7

void setup() {
  Serial.begin(115200);
  while (!Serial) {
    ; // Wait for serial port to connect
  }

  // Set CLK and DT pins to standard INPUT because the board has external 10k pull-ups.
  // Using INPUT_PULLUP here creates a voltage divider with the 10k series resistors,
  // preventing the Arduino pins from dropping low enough to register a logic 0.
  pinMode(PIN_ENC_UL_CLK, INPUT);
  pinMode(PIN_ENC_UL_DT, INPUT);
  pinMode(PIN_ENC_CUR_CLK, INPUT);
  pinMode(PIN_ENC_CUR_DT, INPUT);

  // SW pins have no external pull-ups, so they must use INPUT_PULLUP
  pinMode(PIN_ENC_UL_SW, INPUT_PULLUP);
  pinMode(PIN_ENC_CUR_SW, INPUT_PULLUP);

  Serial.println("Streaming raw states (Format: UL_CLK UL_DT UL_SW | CUR_CLK CUR_DT CUR_SW)");
}

void loop() {
  // Read all pins as fast as possible
  int ul_clk = digitalRead(PIN_ENC_UL_CLK);
  int ul_dt  = digitalRead(PIN_ENC_UL_DT);
  int ul_sw  = digitalRead(PIN_ENC_UL_SW);
  
  int cur_clk = digitalRead(PIN_ENC_CUR_CLK);
  int cur_dt  = digitalRead(PIN_ENC_CUR_DT);
  int cur_sw  = digitalRead(PIN_ENC_CUR_SW);

  // Combine states into a single hash to detect any change
  int currentState = (ul_clk << 5) | (ul_dt << 4) | (ul_sw << 3) |
                     (cur_clk << 2) | (cur_dt << 1) | cur_sw;
  
  static int lastState = -1;

  if (currentState != lastState) {
    lastState = currentState;
    
    // Print the raw values immediately in a very short string
    // to minimize Serial TX buffer blocking
    Serial.print(ul_clk);
    Serial.print(ul_dt);
    Serial.print(ul_sw);
    Serial.print("|");
    Serial.print(cur_clk);
    Serial.print(cur_dt);
    Serial.println(cur_sw);
  }
}
