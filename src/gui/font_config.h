#ifndef FONT_CONFIG_H
#define FONT_CONFIG_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* =====================================================================
 *  font_config.h - Font configuration API
 * ===================================================================== */

/* Load font configuration from XML file (e.g. /fonts/fonts.conf) */
int font_config_load(const char* config_path);

/* Get list of font directories */
int font_config_get_dirs(char* buf, int bufsize);

/* Resolve font family alias (e.g. "sans-serif" -> "Microsoft YaHei") */
int font_config_resolve_alias(const char* family, char* out, int maxlen);

/* Get render parameters for a family/size (hinting, subpixel, lcdfilter) */
int font_config_get_render_params(const char* family, int pixelsize,
                                  int* hinting, int* rgba, int* lcdfilter);

/* Check if config is loaded */
int font_config_ready(void);

#ifdef __cplusplus
}
#endif

#endif /* FONT_CONFIG_H */