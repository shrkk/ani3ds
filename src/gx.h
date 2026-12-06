#ifndef GX_H
#define GX_H
/* drawing for the graphical interface: citro2d on both screens, the system font (UTF-8),
 * shapes, images. Everything here lives in linear memory and is freed by gx_fini (video playback
 * needs that memory and sets the screens up itself). */
#include <3ds.h>
#include <citro2d.h>

#define TOP_W 400
#define BOT_W 320
#define SCR_H 240

/* colours: 0xRRGGBB plus alpha */
#define RGBA(rgb, a) C2D_Color32(((rgb) >> 16) & 255, ((rgb) >> 8) & 255, (rgb) & 255, (a))
#define RGB(rgb) RGBA(rgb, 255)

void gx_set_allow_wide(int allow);
void gx_set_wide(int on);   /* top screen 800 px wide (drawn in 400 px coordinates, twice the detail across) */
int gx_init(void);          /* 0 ok */
void gx_fini(void);
int gx_ready(void);

void gx_frame_begin(void);
void gx_target_top(u32 clear);
void gx_target_bottom(u32 clear);
void gx_frame_end(void);

void gx_rect(float x, float y, float w, float h, u32 c);
void gx_vgrad(float x, float y, float w, float h, u32 top, u32 bottom);
void gx_hgrad(float x, float y, float w, float h, u32 left, u32 right);
void gx_rrect(float x, float y, float w, float h, float r, u32 c);   /* rounded corners */
void gx_frame_rr(float x, float y, float w, float h, float r, float t, u32 c);   /* rounded outline, t thick */
void gx_circle(float x, float y, float r, u32 c);
void gx_tri(float x1, float y1, float x2, float y2, float x3, float y3, u32 c);

/* text (system font, UTF-8, '\n' = new line) */
void gx_shadow(int on);     /* text gets a soft shadow (over pictures) */
float gx_text_w(const char *s, float scale);          /* widest line */
float gx_line_h(float scale);
void gx_text(float x, float y, float scale, u32 c, const char *s);
void gx_text_r(float right, float y, float scale, u32 c, const char *s);
void gx_text_c(float centre, float y, float scale, u32 c, const char *s);
/* one line cut to maxw with an ellipsis; returns the drawn width */
float gx_text_fit(float x, float y, float scale, u32 c, const char *s, float maxw);
/* words wrapped to maxw, at most maxlines (the last one cut with an ellipsis); returns lines drawn */
int gx_text_wrap(float x, float y, float scale, u32 c, const char *s, float maxw, int maxlines);
/* only the layout: out gets the lines joined with '\n' */
int gx_wrap(char *out, size_t cap, const char *s, float scale, float maxw, int maxlines);

/* images: drawn stretched into (x, y, w, h); fill = crop to keep the aspect ratio */
void gx_image(const C2D_Image *img, float x, float y, float w, float h, float alpha);
void gx_image_fill(const C2D_Image *img, float x, float y, float w, float h, float alpha, float dark);
#endif
