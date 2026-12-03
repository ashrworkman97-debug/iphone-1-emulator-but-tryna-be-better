#ifndef IPHONE1_CAMERA_H
#define IPHONE1_CAMERA_H

#include <stddef.h>
#include <stdint.h>

/* macOS host-camera bridge. Permission is requested only after Connect is pressed.
 * start() returns 1 while permission/session setup is pending, or -1 on failure.
 * poll() returns 0 idle, 1 pending, 2 streaming, or -1 failed.
 * read() copies one new 320x240 RGBA frame and returns 1, or 0 if unchanged. */
int iphone1_camera_start(void);
int iphone1_camera_poll(char *message, size_t capacity);
int iphone1_camera_read(uint8_t *rgba, size_t capacity);
void iphone1_camera_stop(void);

#endif
