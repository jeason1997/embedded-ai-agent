#pragma once
#include "agent.h"
#include "cJSON.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

// Only explicit GPIO numbers in this turn can be used for new bindings.
// This checks resource scope, not the user's intent or device type.
static bool pin_mentioned(const char *text,int pin)
{
    for (const char *p=text;*p;p++) {
        if (p!=text && (isalnum((unsigned char)p[-1]) || p[-1]=='_')) continue;
        if (toupper((unsigned char)p[0])!='G' || toupper((unsigned char)p[1])!='P' ||
            toupper((unsigned char)p[2])!='I' || toupper((unsigned char)p[3])!='O') continue;
        const char *q=p+4;
        while (*q==' ' || *q=='\t') q++;
        if (!isdigit((unsigned char)*q)) continue;
        char *end;
        long n=strtol(q,&end,10);
        if (n==pin && !isalnum((unsigned char)*end) && *end!='_' && (*end!='.' || !isdigit((unsigned char)end[1]))) return true;
    }
    return false;
}

static const char *binding_args(const cJSON *obj,const char *text,int v[11])
{
    static const char *const keys[]={"input","output","safe","sda","scl","address","pwm","clk","mosi","miso","cs"};
    int fields=2;
    for (int i=0;i<11;i++) {
        const cJSON *item=cJSON_GetObjectItemCaseSensitive(obj,keys[i]);
        v[i]=-1;
        if (!item) continue;
        fields++;
        if (!cJSON_IsNumber(item) || item->valuedouble!=item->valueint ||
            item->valueint<0 || item->valueint>119) return "参数须为非负整数，地址用十进制";
        v[i]=item->valueint;
        if (i!=2 && i!=5 && !pin_mentioned(text,v[i]))
            return "只能绑定本轮用户明确给出的GPIO编号，请用户确认接线";
    }
    if (fields!=cJSON_GetArraySize(obj)) return "字段重复或不支持，请查api.describe";
    if ((v[1]>=0)!=(v[2]>=0) || v[2]>1) return "output须同时提供safe安全电平0或1";
    if (v[2]<0) v[2]=0;
    int bus=(v[3]>=0)+(v[4]>=0)+(v[5]>=0);
    int spi=(v[7]>=0)+(v[8]>=0)+(v[9]>=0)+(v[10]>=0);
    if (bus && (bus!=3 || v[5]<8)) return "I2C须提供sda、scl、address(7位地址8至119)";
    if (spi && spi!=4) return "SPI须提供clk、mosi、miso、cs";
    if (!bus && !spi && v[0]<0 && v[1]<0 && v[6]<0) return "未指定资源，请查api.describe";
    return NULL;
}

enum { TOOL_MAX=2048 };
typedef struct {
    agent_delta_fn emit;
    void *ctx;
    char head[208], *tool;
    size_t used;
    uint32_t bytes;
    bool visible, overflow, hold;
} stream_t;

static bool all_status(const char *name,int fields)
{
    return fields==1 && (!strcmp(name,"script.list") || !strcmp(name,"script.status"));
}

static bool flush_text(stream_t *s)
{
    if (!s->used) return true;
    if (!s->visible && !s->emit(NULL,s->ctx)) return false;
    s->visible=true;
    s->head[s->used]=0;
    s->used=0;
    return s->emit(s->head,s->ctx);
}

static bool collect(const char *delta,void *ctx)
{
    stream_t *s=ctx;
    if (!delta) return s->emit(NULL,s->ctx);
    s->bytes+=strlen(delta);
    // After a tool receipt, quarantine short preambles before releasing
    // the reply ID. Ordinary conversation streams from the first delta.
    while (!s->tool && *delta) {
        if (!s->visible && !s->used && isspace((unsigned char)*delta)) { delta++; continue; }
        if (*delta=='<' && (!s->hold || s->visible || s->used>=192)) {
            if (!flush_text(s)) return false;
        }
        if (s->used>=sizeof(s->head)-1) return false;
        s->head[s->used++]=*delta++;
        if (s->used>=6 && !memcmp(s->head+s->used-6,"<tool>",6)) {
            // Never execute a call following already published prose.
            if (s->visible) return false;
            s->tool=calloc(1,TOOL_MAX+1);
            if (!s->tool) return false;
            // Retain any preamble so strict parsing rejects mixed replies.
            memcpy(s->tool,s->head,s->used);
            break;
        }
        if (s->used>=192 || !*delta) {
            size_t n=0;
            while (n<5 && n<s->used && s->head[s->used-1-n]!='<') n++;
            if (n<5 && n<s->used && !memcmp(s->head+s->used-1-n,"<tool>",n+1)) continue;
            if (s->used<192 && s->hold && !s->visible) continue;
            if (((unsigned char)*delta & 0xc0)==0x80) continue;
            if (!flush_text(s)) return false;
        }
    }
    if (s->tool) {
        size_t n=strlen(delta);
        if (s->used+n>TOOL_MAX) s->overflow=true;
        else if (!s->overflow) {
            memcpy(s->tool+s->used,delta,n+1);
            s->used+=n;
        }
    }
    return true;
}

// Reject nested structures and embedded NUL before passing a bounded,
// flat object to cJSON. Duplicate and unknown parameters are not accepted.
static cJSON *parse(char *wire)
{
    if (strncmp(wire,"<tool>",6) || strstr(wire,"\\u0000")) return NULL;
    size_t len=strlen(wire);
    while (len && isspace((unsigned char)wire[len-1])) --len;
    if (len<15 || memcmp(wire+len-7,"</tool>",7)) return NULL;
    wire[len-7]=0;
    char *json=wire+6;
    bool quoted=false,escape=false,seen=false;
    for (char *p=json;*p;p++) {
        if (escape) { escape=false; continue; }
        if (quoted && *p=='\\') { escape=true; continue; }
        if (*p=='"') quoted=!quoted;
        if (quoted) continue;
        if (*p=='[' || (*p=='{' && seen)) return NULL;
        if (*p=='{') seen=true;
    }
    if (!seen || quoted) return NULL;
    return cJSON_ParseWithOpts(json,NULL,true);
}
