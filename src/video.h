/* SPDX-License-Identifier: Apache-2.0 */
#ifndef HL_VIDEO_H
#define HL_VIDEO_H

#include <stdint.h>

int hl_video_bind(const char *socket_path);
void hl_video_register(void);
int hl_video_import(int guest_fd, int host_fd, int flags);
int hl_video_map(int guest_fd, uint64_t offset, uint64_t length);

#endif
