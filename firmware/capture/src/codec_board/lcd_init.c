// Neutralized for the capture firmware. The board's LCD init path is unused
// here (we drive the e-paper with GxEPD2 and only use the codec for audio),
// and the original lcd_init.c used esp_lcd panel APIs that were renamed in
// newer ESP-IDF. Providing the declared symbol keeps the link happy.
int board_lcd_init(void) { return 0; }
