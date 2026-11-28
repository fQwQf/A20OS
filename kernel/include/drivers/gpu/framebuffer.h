#ifndef _FRAMEBUFFER_H
#define _FRAMEBUFFER_H
#include "core/types.h"
#include "uapi/a20/framebuffer.h"

struct class_device;
struct vfile;
bool fb_device_has_scanout(struct class_device *publication);
int fb_file_open(struct vfile *file, struct class_device *publication);

#endif
