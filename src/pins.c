/* User-chosen launchers. Store bundle IDs, so names and icons follow upgrades. */
#include "compositor.h"
#include <apps.h>
#include <controls.h>
#include <icons.h>
#include <layout.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int comp_pin_index(const compositor_t *c, const char *id)
{
    for (int i=0; i<c->npins; ++i)
        if (!strcmp(id,c->pins[i].id)) return i;
    return -1;
}

/* Bake the label and icon together only when the list changes. Use an
 * opaque label on a dark plate so even a white wallpaper stays readable. */
static int make_tile(compositor_t *c, desktop_pin_t *pin, const glyph_app_t *app)
{
    int scale = comp_scale_quarters(c->fb.w,c->fb.h);
    int w = 28*scale, h = 22*scale;
    uint32_t *buf = malloc((size_t)w*h*sizeof(*buf));
    if (!buf) return 0;
    for (int i=0; i<w*h; ++i) buf[i]=C_PANEL_CLEAR;
    surface_t tile = { buf,w,h,w };
    glyph_ui_t ui = {0};
    glyph_ui_begin(&ui,&tile,112);
    glyph_icon_draw(&tile,app->id,app->name,8*scale,scale,12*scale);
    int width = glyph_ui_width(&ui,15,app->name)+18;
    if (width > 112) width=112;
    glyph_rect_t r = {(112-width)/2,56,width,26};
    glyph_ui_box(&ui,r,12,0x182039);
    glyph_ui_text(&ui,glyph_inset4(r,0,6,0,6),15,GLYPH_CENTER,app->name,0xfafaff);
    snprintf(pin->id,sizeof(pin->id),"%s",app->id);
    pin->image=tile;
    return 1;
}

static void arrange(compositor_t *c)
{
    int scale=comp_scale_quarters(c->fb.w,c->fb.h);
    int rows=(c->fb.h-WORK_BOTTOM_RESERVE-48)/(24*scale);
    if (rows<1) rows=1;
    for (int i=0; i<c->npins; ++i) {
        desktop_pin_t *p = &c->pins[i];
        p->x=(4+30*(i/rows))*scale;
        p->y=48+24*scale*(i%rows);
    }
    c->pin_pressed=0;
    c->full_redraw=1;
}

static int config_path(char *path, size_t len, int create)
{
    const char *home=getenv("HOME");
    if (!home || !*home || strlen(home)+40>=len) return 0;
    if (create) {
        snprintf(path,len,"%s/.config",home);
        mkdir(path,0700);
        snprintf(path,len,"%s/.config/aegis",home);
        mkdir(path,0700);
    }
    snprintf(path,len,"%s/.config/aegis/desktop-pins",home);
    return 1;
}

void comp_load_pins(compositor_t *c)
{
    char path[512],id[66];
    if (!config_path(path,sizeof(path),0)) return;
    FILE *fp=fopen(path,"r");
    if (!fp) return;
    while (c->npins<MAX_PINS && fgets(id,sizeof(id),fp)) {
        id[strcspn(id,"\r\n")]=0;
        glyph_app_t app;
        if (comp_pin_index(c,id)<0 && glyph_apps_find(id,&app) &&
            make_tile(c,&c->pins[c->npins],&app)) ++c->npins;
    }
    fclose(fp);
    arrange(c);
}

/* Publish the new list before changing the screen. A failed save must
 * leave the old launchers intact, including when removing the last one. */
static int save(const compositor_t *c, const char *add, int skip)
{
    char path[512],tmp[528];
    if (!config_path(path,sizeof(path),1)) return 0;
    snprintf(tmp,sizeof(tmp),"%s.XXXXXX",path);
    int fd=mkstemp(tmp);
    if (fd<0) return 0;
    int ok=1;
    for (int i=0; i<c->npins; ++i)
        if (i!=skip && dprintf(fd,"%s\n",c->pins[i].id)<0) ok=0;
    if (add && dprintf(fd,"%s\n",add)<0) ok=0;
    if (close(fd) || !ok || rename(tmp,path)) {
        unlink(tmp);
        return 0;
    }
    return 1;
}

int comp_toggle_pin(compositor_t *c, const char *id)
{
    int i=comp_pin_index(c,id);
    if (i>=0) {
        if (!save(c,NULL,i)) return 0;
        free(c->pins[i].image.buf);
        --c->npins;
        memmove(c->pins+i,c->pins+i+1,(c->npins-i)*sizeof(*c->pins));
    } else {
        glyph_app_t app;
        if (c->npins==MAX_PINS || !glyph_apps_find(id,&app)) return 0;
        desktop_pin_t *pin=&c->pins[c->npins];
        if (!make_tile(c,pin,&app)) return 0;
        if (!save(c,id,-1)) { free(pin->image.buf); return 0; }
        ++c->npins;
    }
    arrange(c);
    return 1;
}
