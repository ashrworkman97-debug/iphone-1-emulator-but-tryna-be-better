#include "iphone1_camera.h"

#ifndef __APPLE__
#include <stdio.h>

int iphone1_camera_start(void) { return -1; }
int iphone1_camera_poll(char *message, size_t capacity) {
    if (message && capacity)
        snprintf(message, capacity, "%s", "Host webcam capture is available in the macOS app.");
    return -1;
}
int iphone1_camera_read(uint8_t *rgba, size_t capacity) {
    (void)rgba; (void)capacity;
    return 0;
}
void iphone1_camera_stop(void) {}
#endif
