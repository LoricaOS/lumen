#include <assert.h>
#include <idle_power.h>

int main(void)
{
    char temp[]="/tmp/lumen-power-XXXXXX", path[480];
    assert(mkdtemp(temp) && !setenv("HOME",temp,1));
    glyph_power_t p=glyph_power_load();
    assert(glyph_idle_level(p,0,299)==0 && glyph_idle_level(p,0,300)==1);
    assert(glyph_idle_level(p,0,900)==2 && glyph_idle_level(p,1,900)==1);
    assert(glyph_idle_level(p,1,1800)==2);
    p.awake=1;
    assert(glyph_power_save(p) && glyph_power_load().awake==1);
    assert(!glyph_idle_level(glyph_power_load(),0,3601));
    p.awake=0;
    p.blank[0]=60;
    assert(!glyph_power_save(p) && glyph_power_load().awake==1);
    p.dim[0]=0;
    assert(glyph_power_save(p) && glyph_idle_level(glyph_power_load(),0,60)==2);
    const char invalid[]="v1 0 60 30 40 1 extra";
    assert(power_store("power.conf",invalid,strlen(invalid)));
    assert(glyph_power_load().dim[0]==300);
    glyph_history_t h={0},loaded={0};
    assert(!glyph_charge_push(&h,(glyph_charge_t){20,-1,1}));
    assert(!glyph_charge_push(&h,(glyph_charge_t){20,101,0}));
    assert(glyph_charge_push(&h,(glyph_charge_t){20,92,0}));
    assert(!glyph_charge_push(&h,(glyph_charge_t){79,90,0}));
    assert(glyph_charge_push(&h,(glyph_charge_t){80,91,0}));
    assert(glyph_minutes_left(&h)==-1);
    assert(glyph_charge_push(&h,(glyph_charge_t){140,90,0}));
    assert(glyph_minutes_left(&h)==90);
    assert(power_store("power-history",(const char *)&h,sizeof(h)));
    assert(glyph_charge_load(&loaded,141) && glyph_minutes_left(&loaded)==90);
    assert(!glyph_charge_load(&loaded,300) && !loaded.count);
    assert(!glyph_charge_load(&loaded,42) && !loaded.count);
    assert(glyph_charge_push(&h,(glyph_charge_t){200,89,1}) && glyph_minutes_left(&h)==-1);
    assert(glyph_charge_push(&h,(glyph_charge_t){260,89,0}) && glyph_minutes_left(&h)==-1);
    for (int i=0;i<65;++i) assert(glyph_charge_push(&h,(glyph_charge_t){320+60*i,89-i,0}));
    assert(h.count==POWER_HISTORY && h.sample[0].percent==84 && glyph_minutes_left(&h)==25);
    assert(glyph_charge_push(&h,(glyph_charge_t){6000,24,0}) && glyph_minutes_left(&h)==-1);
    assert(power_path(path,"power.conf",0) && !unlink(path));
    assert(power_path(path,"power-history",0) && !unlink(path));
    snprintf(path,sizeof(path),"%s/.config/aegis",temp);
    assert(!rmdir(path));
    snprintf(path,sizeof(path),"%s/.config",temp);
    assert(!rmdir(path) && !rmdir(temp));
    puts("power: PASS (AC and battery timers, keep awake, stored settings, history and discharge estimates)");
}
