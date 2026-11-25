#ifndef A20_UAPI_DRM_KMS_H
#define A20_UAPI_DRM_KMS_H

/* Linux DRM mode-setting ABI used by the software scanout test. */
typedef __UINT16_TYPE__ a20_drm_u16;
typedef __UINT32_TYPE__ a20_drm_u32;
typedef __UINT64_TYPE__ a20_drm_u64;

#define DRM_IOCTL_MODE_GETRESOURCES    0xc04064a0UL
#define DRM_IOCTL_MODE_GETCONNECTOR     0xc05064a7UL
#define DRM_IOCTL_MODE_SETCRTC          0xc06864a2UL
#define DRM_IOCTL_MODE_ADDFB            0xc01c64aeUL
#define DRM_IOCTL_MODE_RMFB             0xc00464afUL
#define DRM_IOCTL_MODE_PAGE_FLIP        0xc01864b0UL
#define DRM_IOCTL_MODE_CREATE_DUMB      0xc02064b2UL
#define DRM_IOCTL_MODE_MAP_DUMB         0xc01064b3UL
#define DRM_IOCTL_MODE_DESTROY_DUMB     0xc00464b4UL

struct drm_mode_modeinfo {
    a20_drm_u32 clock;
    a20_drm_u16 hdisplay;
    a20_drm_u16 hsync_start;
    a20_drm_u16 hsync_end;
    a20_drm_u16 htotal;
    a20_drm_u16 hskew;
    a20_drm_u16 vdisplay;
    a20_drm_u16 vsync_start;
    a20_drm_u16 vsync_end;
    a20_drm_u16 vtotal;
    a20_drm_u16 vscan;
    a20_drm_u32 vrefresh;
    a20_drm_u32 flags;
    a20_drm_u32 type;
    char name[32];
};

struct drm_mode_card_res {
    a20_drm_u64 fb_id_ptr;
    a20_drm_u64 crtc_id_ptr;
    a20_drm_u64 connector_id_ptr;
    a20_drm_u64 encoder_id_ptr;
    a20_drm_u32 count_fbs;
    a20_drm_u32 count_crtcs;
    a20_drm_u32 count_connectors;
    a20_drm_u32 count_encoders;
    a20_drm_u32 min_width;
    a20_drm_u32 max_width;
    a20_drm_u32 min_height;
    a20_drm_u32 max_height;
};

struct drm_mode_crtc {
    a20_drm_u64 set_connectors_ptr;
    a20_drm_u32 count_connectors;
    a20_drm_u32 crtc_id;
    a20_drm_u32 fb_id;
    a20_drm_u32 x;
    a20_drm_u32 y;
    a20_drm_u32 gamma_size;
    a20_drm_u32 mode_valid;
    struct drm_mode_modeinfo mode;
};

struct drm_mode_get_connector {
    a20_drm_u64 encoders_ptr;
    a20_drm_u64 modes_ptr;
    a20_drm_u64 props_ptr;
    a20_drm_u64 prop_values_ptr;
    a20_drm_u32 count_modes;
    a20_drm_u32 count_props;
    a20_drm_u32 count_encoders;
    a20_drm_u32 encoder_id;
    a20_drm_u32 connector_id;
    a20_drm_u32 connector_type;
    a20_drm_u32 connector_type_id;
    a20_drm_u32 connection;
    a20_drm_u32 mm_width;
    a20_drm_u32 mm_height;
    a20_drm_u32 subpixel;
    a20_drm_u32 pad;
};

struct drm_mode_fb_cmd {
    a20_drm_u32 fb_id;
    a20_drm_u32 width;
    a20_drm_u32 height;
    a20_drm_u32 pitch;
    a20_drm_u32 bpp;
    a20_drm_u32 depth;
    a20_drm_u32 handle;
};

struct drm_mode_crtc_page_flip {
    a20_drm_u32 crtc_id;
    a20_drm_u32 fb_id;
    a20_drm_u32 flags;
    a20_drm_u32 reserved;
    a20_drm_u64 user_data;
};

struct drm_mode_create_dumb {
    a20_drm_u32 height;
    a20_drm_u32 width;
    a20_drm_u32 bpp;
    a20_drm_u32 flags;
    a20_drm_u32 handle;
    a20_drm_u32 pitch;
    a20_drm_u64 size;
};

struct drm_mode_map_dumb {
    a20_drm_u32 handle;
    a20_drm_u32 pad;
    a20_drm_u64 offset;
};

struct drm_mode_destroy_dumb {
    a20_drm_u32 handle;
};

#endif
