#pragma once
// The boot page: the name, the version tag, the caller's info lines, a quip.
// Draws into the current TFT state; the caller holds the delay.
void bootscreen_draw(const char *version, const char *const *lines, int n);
// more log lines under the ones bootscreen_draw left (the card and host lines, once the card is mounted)
void bootscreen_more(const char *const *lines, int n);
