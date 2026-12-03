#ifndef IPHONE1_INSTALLER_H
#define IPHONE1_INSTALLER_H

#include "iphone1_guestfs.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool iphone1_installer_install_ipa(const char *ipa_path,
                                   uint8_t *guest_ram, size_t guest_ram_size,
                                   const iphone1_guest_volume_t *volume,
                                   char *bundle_name, size_t bundle_capacity,
                                   char *message, size_t message_capacity);

#endif
