// wokwi.com web editor only: its ESP32 toolchain is the Arduino core, which owns app_main().
// Add aeria_node.c (from ../main) next to this file; all the firmware logic is there, in C.
extern "C" void aeria_node_run(void);

void setup() { aeria_node_run(); }   // never returns: ends in deep sleep
void loop() {}
