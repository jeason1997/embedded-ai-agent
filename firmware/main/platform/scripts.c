#include "scripts.h"
#include "driver/gpio.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lua.h"
#include "lauxlib.h"

#include "nvs.h"
#include "script_io.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#define LIMIT (32 * 1024)
typedef struct {
    size_t used, peak;
} budget_t;

static void *allocate(void *ctx, void *ptr, size_t old, size_t size)
{
    budget_t *b = ctx;
    if (!ptr) old = 0;  // Lua supplies a type tag on a new allocation.
    if (!size) {
        free(ptr);
        b->used -= old;
        return NULL;
    }
    if (size > LIMIT - (b->used - old)) return NULL;
    void *next = realloc(ptr, size);
    if (!next) return NULL;
    b->used = b->used - old + size;
    if (b->peak < b->used) b->peak = b->used;
    return next;
}

typedef struct {
    const char *source;
    lua_State *thread;
    int64_t due;
    unsigned runs;
    int load_status;
    bool exhausted;
    int64_t stamp;
    lua_Number value;
    io_t io;
} job_t;

static job_t *current(lua_State *L)
{
    return *(job_t **)lua_getextraspace(L);
}

static int sample(lua_State *L);

static int publish(lua_State *L)
{
    job_t *j=current(L);
    lua_Number v=luaL_checknumber(L,1);
    if (!(v>=-1e9 && v<=1e9)) return luaL_error(L,"invalid sample");
    j->value=v;
    j->stamp=esp_timer_get_time();
    return 0;
}

static int now_ms(lua_State *L)
{
    lua_pushinteger(L,esp_timer_get_time()/1000);
    return 1;
}

static int wait_ms(lua_State *L)
{
    lua_Integer ms = luaL_checkinteger(L, 1);
    if (ms < 10 || ms > 60000) return luaL_error(L, "invalid delay");
    current(L)->due = esp_timer_get_time() + ms * 1000;
    return lua_yield(L, 0);
}

static void timeout(lua_State *L, lua_Debug *ar)
{
    current(L)->exhausted = true;
    lua_pushnil(L);
    lua_error(L);
}

// Called under pcall, including coroutine creation and environment setup.
// The parent stack roots each live coroutine until explicitly stopped.
static int prepare(lua_State *L)
{
    job_t *j = lua_touserdata(L, 1);
    lua_State *co = lua_newthread(L);
    *(job_t **)lua_getextraspace(co) = j;
    j->load_status = luaL_loadbufferx(L, j->source, strlen(j->source), "=task", "t");
    if (j->load_status != LUA_OK) return lua_error(L);
    lua_newtable(L);
    lua_pushcfunction(L, wait_ms);
    lua_setfield(L, -2, "wait_ms");
    lua_pushcfunction(L,publish);
    lua_setfield(L,-2,"publish");
    lua_pushcfunction(L,sample);
    lua_setfield(L,-2,"sample");
    lua_pushcfunction(L,now_ms);
    lua_setfield(L,-2,"now_ms");
    io_register(L, &j->io);
    lua_setupvalue(L, -2, 1);
    lua_xmove(L, co, 1);
    j->thread = co;
    return 1;
}

static int start(lua_State *L, job_t *j)
{
    lua_pushcfunction(L, prepare);
    lua_pushlightuserdata(L, j);
    int rc = lua_pcall(L, 1, 1, 0);
    if (rc != LUA_OK) lua_pop(L, 1);
    return j->load_status != LUA_OK ? j->load_status : rc;
}

static int step(job_t *j)
{
    j->io.calls = 0;
    int results;
    lua_sethook(j->thread, timeout, LUA_MASKCOUNT, 10000);
    ++j->runs;
    int rc=lua_resume(j->thread, NULL, 0, &results);
    if (rc==LUA_YIELD && j->runs==1) lua_gc(j->thread,LUA_GCCOLLECT);
    return rc;
}

static void report(const char *phase, budget_t *b)
{
    printf("[lua] %s used=%u peak=%u free=%u min=%u largest=%u stack=%u\n",
           phase, (unsigned)b->used, (unsigned)b->peak,
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
           (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

static bool probes(lua_State *L, budget_t *b)
{
    static const struct {
        const char *source;
        int expected;
        bool limit;
    } cases[] = {
        {"x=1", LUA_OK},
        {"if x or io or os or debug or require or load then bad() end", LUA_OK},
        {"local =", LUA_ERRSYNTAX},
        {"\x1bLua", LUA_ERRSYNTAX},
        {"missing()", LUA_ERRRUN},
        {"while true do end", LUA_ERRRUN, true},
        {"local t={} for i=1,2000 do t[i]={} end", LUA_ERRMEM},
        {"wait_ms(10) bad()", LUA_YIELD},
        {"return 42", LUA_OK},
    };
    for (unsigned i = 0; i < sizeof(cases)/sizeof(*cases); i++) {
        job_t j = { .source = cases[i].source };
        int rc = start(L, &j);
        if (rc == LUA_OK) {
            rc = step(&j);
            lua_pop(L, 1); // also cancels the suspended job
        }
        printf("[lua] probe=%u rc=%d limit=%d peak=%u\n", i, rc, j.exhausted, (unsigned)b->peak);
        if (rc != cases[i].expected || j.exhausted != cases[i].limit) return false;
        lua_gc(L, LUA_GCCOLLECT);
    }
    return true;
}

#define SLOTS 3
typedef struct {
    uint32_t version;
    pins_t pins;
    char code[SOURCE_MAX+1];
} image_t;
typedef struct {
    job_t job;
    lua_State *vm;
    int root;
    char error[96];
} slot_t;
static slot_t slots[SLOTS];
static lua_State *shared;
static char last_event[SLOTS][144];

static void note(int i,const char *event)
{
    snprintf(last_event[i],sizeof(last_event[i]),"ms=%lld runs=%u %.86s",
             (long long)(esp_timer_get_time()/1000),slots[i].job.runs,event);
}
// A driver is a normal slot. Consumers only get a fresh numeric sample;
// no Lua objects or hardware permissions cross VM boundaries.
static int sample(lua_State *L)
{
    lua_Integer i=luaL_checkinteger(L,1), age=luaL_checkinteger(L,2);
    if (i<0 || i>=SLOTS || age<1 || age>60000) return luaL_error(L,"invalid dependency");
    slot_t *s=&slots[i];
    if (!s->vm || !s->job.stamp || esp_timer_get_time()-s->job.stamp>age*1000)
        lua_pushnil(L);
    else lua_pushnumber(L,s->job.value);
    return 1;
}

static image_t *candidate;
#define draft (*candidate)
static int target=-1;
static bool reviewed;
// Local, one-shot bindings for a vacant slot. Persist only with its image.
static pins_t pending_bus[SLOTS];
static nvs_handle_t store;
static budget_t pool;
static QueueHandle_t queue;
static bool get_image(int i, image_t *img)
{
    char key[]="slot0";
    key[4]+=(char)i;
    size_t len=sizeof(*img);
    memset(img,0,len);
    return nvs_get_blob(store,key,img,&len)==ESP_OK && len>offsetof(image_t,code)+1 &&
           img->code[0] && !img->code[SOURCE_MAX] && io_valid(&img->pins);
}

static bool save(int i,const image_t *img)
{
    char key[]="slot0";
    key[4]+=(char)i;
    esp_err_t rc=img ? nvs_set_blob(store,key,img,offsetof(image_t,code)+strlen(img->code)+1)
                     : nvs_erase_key(store,key);
    return (rc==ESP_OK || (!img && rc==ESP_ERR_NVS_NOT_FOUND)) && nvs_commit(store)==ESP_OK;
}

static void release_slot(slot_t *s)
{
    pins_t saved=s->job.io.pins;
    io_close(&s->job.io);
    s->job.io.pins=saved;
    if (s->vm) {
        lua_pushnil(shared);
        lua_replace(shared,s->root);
        lua_gc(shared,LUA_GCCOLLECT);
    }
    s->vm=NULL;
}

static bool advance(slot_t *s)
{
    int rc=step(&s->job);
    if (rc==LUA_YIELD) return true;
    const char *msg=lua_type(s->job.thread,-1)==LUA_TSTRING ? lua_tostring(s->job.thread,-1) : NULL;
    snprintf(s->error,sizeof(s->error),"rc=%d %.72s",rc,s->job.exhausted ? "instruction limit" :
             rc==LUA_OK ? "task must yield" : msg ? msg : "runtime error");
    release_slot(s);
    return false;
}

static bool launch(slot_t *s,const image_t *im,bool live)
{
    *s=(slot_t){.job={.source=im->code,.io={.pins=im->pins}}};
    // Fixed parent-stack roots, including one extra for dry runs.
    s->root=live ? (int)(s-slots)+1 : SLOTS+1;
    if (start(shared,&s->job)!=LUA_OK) {
        strcpy(s->error,"compile or memory failure");
        lua_gc(shared,LUA_GCCOLLECT);
        return false;
    }
    lua_replace(shared,s->root);
    s->vm=shared;
    lua_gc(shared,LUA_GCCOLLECT);
    if (live && !io_open(&s->job.io)) {
        strcpy(s->error,"resource unavailable");
    } else {
        s->job.source=NULL;
        return advance(s);
    }
    release_slot(s);
    return false;
}

static bool enabled(int i,bool on)
{
    char key[]="run0";
    key[3]+=i;
    return nvs_set_u8(store,key,on)==ESP_OK && nvs_commit(store)==ESP_OK;
}

static void recover(int i)
{
    slot_t *s=&slots[i];
    note(i,s->error);
    printf("[lua] fault slot=%d %s\n",i,s->error);
    image_t prev;
    if (get_image(i+SLOTS,&prev) &&
        !memcmp(&prev.pins,&s->job.io.pins,sizeof(pins_t)) &&
        save(i,&prev) && save(i+SLOTS,NULL) && launch(s,&prev,true)) {
        puts("[lua] rollback");
        return;
    }
    enabled(i,false);
}

// Probe only the specified pair. No data writes and no output/PWM activation.
static bool probe_bus(const pins_t *p,bool discover,char *out,size_t cap)
{
    io_t probe={.pins={-1,-1,0,p->sda,p->scl,p->address,-1,-1,-1,-1,-1}};
    if (!io_open(&probe)) {
        snprintf(out,cap,"I2C unavailable");
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(20)+1);
    int sda=gpio_get_level(p->sda),scl=gpio_get_level(p->scl);
    esp_err_t rc=i2c_master_probe(probe.bus,p->address,30);
    if (rc!=ESP_OK) {
        snprintf(out,cap,"no ACK address=0x%02x %s idle SDA=%d SCL=%d; not bound or installed",
                 p->address,esp_err_to_name(rc),sda,scl);
        if (discover && sda && scl && rc==ESP_ERR_NOT_FOUND) {
            int found=0,checked=1;
            int64_t deadline=esp_timer_get_time()+150000;
            for (int a=8;a<120 && esp_timer_get_time()<deadline;a++) {
                if (a==p->address) continue;
                esp_err_t r=i2c_master_probe(probe.bus,a,10);
                if (r!=ESP_OK && r!=ESP_ERR_NOT_FOUND) break;
                checked++;
                if (r==ESP_OK) {
                    size_t n=strlen(out);
                    snprintf(out+n,cap-n," ACK=0x%02x",a);
                    found++;
                }
            }
            size_t n=strlen(out);
            snprintf(out+n,cap-n," checked=%d/112 found=%d",checked,found);
        }
    }
    io_close(&probe);
    return rc==ESP_OK;
}

static __attribute__((noinline)) const char *command(const char *line,char *out,size_t cap)
{
    char op[16];
    int i,off=0;
    if (sscanf(line,"%15s %1d %n",op,&i,&off)!=2) return "usage: OP 0..2 [args]";
    if (i<0 || i>=SLOTS) return "invalid slot";
    const char *arg=line+off;
    slot_t *s=&slots[i];
    image_t old;
    bool exists=get_image(i,&old);
    bool wired=!strcmp(op,"create_io");
    pins_t requested={0};
    if (wired || !strcmp(op,"check_io")) {
        if (exists || pending_bus[i].address) return "slot occupied or locally reserved";
        pins_t *p=&requested;
        int n=0;
        if (sscanf(arg,"%d%d%d%d%d%d%d%d%d%d%d %n",&p->input,&p->output,&p->safe,
            &p->sda,&p->scl,&p->address,&p->pwm,&p->clk,&p->mosi,&p->miso,&p->cs,&n)!=11 ||
            !io_valid(p)) return "invalid, reserved or duplicate pins";
        if (!io_available(p)) return "pin or controller busy; inspect script.bindings";
        arg+=n;
        if (p->sda>=0 && !probe_bus(p,!wired,out,cap)) return NULL;
        if (!wired) return p->sda>=0 ? "ready I2C ACK" : "ready pins only; hardware unverified";
    }
    if (!strcmp(op,"bind_i2c")) {
        if (exists) return "slot occupied";
        pins_t p={-1,-1,0,-1,-1,-1,-1,-1,-1,-1,-1};
        char extra;
        if (sscanf(arg,"%d%d%i %c",&p.sda,&p.scl,&p.address,&extra)!=3 ||
            p.sda<0 || !io_valid(&p)) return "usage: bind_i2c SLOT SDA SCL ADDRESS";
        if (!probe_bus(&p,false,out,cap)) return NULL;
        pending_bus[i]=p;
        return "ACK; bound until install or reboot";
    }
    if (!strcmp(op,"unbind")) {
        if (exists) return "slot occupied";
        pending_bus[i]=(pins_t){0};
        return "ok";
    }
    if (!strcmp(op,"level")) {
        snprintf(out,cap,"gpio=%d level=%d ms=%lld",exists ? old.pins.output : -1,
                 io_level(&s->job.io),(long long)(esp_timer_get_time()/1000));
        return NULL;
    }
    if (!strcmp(op,"logs")) {
        snprintf(out,cap,"%s",last_event[i][0] ? last_event[i] : "no event since boot");
        return NULL;
    }
    if (!strcmp(op,"status")) {
        snprintf(out,cap,"slot=%d v=%lu running=%d gpio=%d runs=%u bytes=%u stack=%u value=%.3f age_ms=%ld %s",i,
            (unsigned long)old.version,!!s->vm,exists ? old.pins.output : -1,s->job.runs,(unsigned)pool.used,
            (unsigned)uxTaskGetStackHighWaterMark(NULL),(double)s->job.value,
            s->vm && s->job.stamp ? (long)((esp_timer_get_time()-s->job.stamp)/1000) : -1L,s->error);
        if (!exists && pending_bus[i].address) {
            size_t n=strlen(out);
            pins_t p=pending_bus[i];
            snprintf(out+n,cap-n," pending I2C sda=%d scl=%d address=%d",p.sda,p.scl,p.address);
        }
        return NULL;
    }
    if (!strcmp(op,"bindings")) {
        if (!exists && !pending_bus[i].address) return "slot empty; no bindings";
        pins_t p=exists ? old.pins : pending_bus[i];
        snprintf(out,cap,"input=%d output=%d safe=%d sda=%d scl=%d address=%d pwm=%d clk=%d mosi=%d miso=%d cs=%d",
                 p.input,p.output,p.safe,p.sda,p.scl,p.address,p.pwm,p.clk,p.mosi,p.miso,p.cs);
        return NULL;
    }
    if (!strcmp(op,"hardware")) {
        return exists && (old.pins.input>=0 || old.pins.output>=0 || old.pins.pwm>=0 ||
            old.pins.sda>=0 || old.pins.clk>=0) ? "yes" : "no";
    }
    if (!strcmp(op,"source")) {
        snprintf(out,cap,"%s",exists ? old.code : "");
        return NULL;
    }
    if (!strcmp(op,"stop") || !strcmp(op,"remove")) {
        if (!exists) return "slot empty";
        note(i,op);
        release_slot(s);
        if (!enabled(i,false)) return "stopped; persistence failed";
        if (!strcmp(op,"remove")) {
            if (target==i) target=-1;
            if (!save(i,NULL) || !save(i+SLOTS,NULL)) return "storage error";
        }
        return "ok";
    }
    bool update=!strcmp(op,"update");
    if (update && !exists) return "slot empty";
    if (!strcmp(op,"create") && exists) return "slot occupied";
    if (!strcmp(op,"test")) {
        if (!*arg || strlen(arg)>SOURCE_MAX) return "invalid size";
        image_t test={0};
        strcpy(test.code,arg);
        slot_t trial;
        if (!launch(&trial,&test,false)) {
            snprintf(out,cap,"test failed: %s",trial.error);
            return NULL;
        }
        release_slot(&trial);
        return "first slice passed; no hardware accessed";
    }
    bool software=wired || update || !strcmp(op,"create");
    if (software || !strcmp(op,"stage")) {
        if (software && !update && exists && (old.pins.input>=0 || old.pins.output>=0 ||
                old.pins.pwm>=0 || old.pins.sda>=0 || old.pins.clk>=0))
            return "hardware slot requires local review";
        target=-1;
        if (!candidate) candidate=malloc(sizeof(*candidate));
        if (!candidate) return "no memory";
        if (!*arg || strlen(arg)>SOURCE_MAX) return "invalid size";
        draft=(image_t){.version=old.version+1,.pins={-1,-1,0,-1,-1,-1,-1,-1,-1,-1,-1}};
        if (wired) draft.pins=requested;
        if (update && exists) draft.pins=old.pins;
        if (software && !exists && pending_bus[i].address) draft.pins=pending_bus[i];
        strcpy(draft.code,arg);
        slot_t trial;
        if (!launch(&trial,&draft,false)) {
            free(candidate);
            candidate=NULL;
            snprintf(out,cap,"test failed: %s",trial.error);
            return NULL;
        }
        release_slot(&trial);
        reviewed=false;
        target=i;
        if (!software) return "staged";
    }
    if (!strcmp(op,"pins") && target==i) {
        pins_t p;
        if (sscanf(arg,"%d%d%d%d%d%d%d%d%d%d%d",&p.input,&p.output,&p.safe,
            &p.sda,&p.scl,&p.address,&p.pwm,&p.clk,&p.mosi,&p.miso,&p.cs)!=11 ||
            !io_valid(&p)) return "invalid pins";
        reviewed=false;
        draft.pins=p;
        return "ok";
    }
    if (!strcmp(op,"show") && target==i) {
        pins_t p=draft.pins;
        printf("[lua] pins %d %d %d %d %d %d %d %d %d %d %d\n",p.input,p.output,
            p.safe,p.sda,p.scl,p.address,p.pwm,p.clk,p.mosi,p.miso,p.cs);
        for (const unsigned char *c=(void*)draft.code;*c;c++)
            if (*c<32 || *c>=127) printf("\\x%02x",*c); else putchar(*c);
        puts("");
        reviewed=true;
        return "reviewed";
    }
    bool install=software || (!strcmp(op,"install") && target==i && reviewed);
    bool rollback=!strcmp(op,"rollback");
    if (install || rollback || (!strcmp(op,"start") && exists)) {
        image_t next=install ? draft : old;
        if (rollback && !get_image(i+SLOTS,&next)) return "no previous version";
        if (rollback && memcmp(&next.pins,&old.pins,sizeof(pins_t))) return "pin grant changed";
        bool running=s->vm!=NULL;
        release_slot(s);
        if (!launch(s,&next,true)) {
            note(i,s->error);
            snprintf(out,cap,"start failed: %s",s->error);
            if (running && exists && !launch(s,&old,true)) enabled(i,false);
            return NULL;
        }
        if (((install || rollback) && (!save(i+SLOTS,exists ? &old : NULL) || !save(i,&next))) ||
            !enabled(i,true)) {
            release_slot(s);
            save(i,exists ? &old : NULL);
            if (running && exists) launch(s,&old,true);
            return "storage error";
        }
        pending_bus[i]=(pins_t){0};
        note(i,op);
        target=-1;
        free(candidate);
        candidate=NULL;
        return "ok";
    }
    return "unknown command or missing draft";
}

typedef struct {
    const char *line;
    char *reply;
    size_t size;
    SemaphoreHandle_t done;
} request_t;

void script_command(const char *line,char *reply,size_t size)
{
    request_t r={line,reply,size,xSemaphoreCreateBinary()};
    if (!r.done || !queue || xQueueSend(queue,&r,0)!=pdTRUE) snprintf(reply,size,"unavailable");
    else xSemaphoreTake(r.done,portMAX_DELAY);
    if (r.done) vSemaphoreDelete(r.done);
}

static void scheduler(void *arg)
{
    lua_State *L=lua_newstate(allocate,&pool);
    if (!L) goto fail;
    report("init",&pool);
    bool pass=probes(L,&pool);
    shared=L;
    lua_settop(L,SLOTS+1);
    if (!pass || nvs_open("automation",NVS_READWRITE,&store)!=ESP_OK) goto fail;
    for (int i=0;i<SLOTS;i++) {
        char key[]="run0";
        key[3]+=i;
        uint8_t run=0;
        image_t im;
        if (nvs_get_u8(store,key,&run)==ESP_OK && run && get_image(i,&im) &&
            !launch(&slots[i],&im,true)) recover(i);
    }
    queue=xQueueCreate(2,sizeof(request_t));
    if (!queue) goto fail;
    report("ready",&pool);
    for (;;) {
        int64_t due=esp_timer_get_time()+1000000;
        for (int i=0;i<SLOTS;i++) {
            slot_t *s=&slots[i];
            if (s->vm && s->job.io.deadline && s->job.io.deadline<=esp_timer_get_time()) {
                release_slot(s);
                strcpy(s->error,"output lease expired");
                note(i,s->error);
                enabled(i,false);
            }
            if (s->vm && s->job.due<=esp_timer_get_time() && !advance(s)) recover(i);
            if (s->vm && s->job.io.deadline && s->job.io.deadline<due) due=s->job.io.deadline;
            if (s->vm && s->job.due<due) due=s->job.due;
        }
        int64_t ms=(due-esp_timer_get_time())/1000;
        request_t r;
        if (xQueueReceive(queue,&r,ms>0 ? pdMS_TO_TICKS(ms)+1 : 1)) {
            const char *msg=command(r.line,r.reply,r.size);
            if (msg) snprintf(r.reply,r.size,"%s",msg);
            xSemaphoreGive(r.done);
        }
    }
fail:
    puts("[lua] unavailable");
    vTaskDelete(NULL);
}

void scripts_start(void)
{
    if (xTaskCreate(scheduler,"lua",11264,NULL,2,NULL)!=pdPASS) puts("[lua] no worker");
}
