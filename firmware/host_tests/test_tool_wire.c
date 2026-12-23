#include "tool_wire.h"
#include <assert.h>
#include <stdio.h>

static bool sink(const char *text, void *ctx)
{
    if (text) strcat((char *)ctx,text);
    return true;
}

int main(void)
{
    int pins[11];
    cJSON *binding=cJSON_Parse("{\"name\":\"script.bind\",\"slot\":1,\"scl\":3,\"sda\":1,\"address\":42}");
    assert(binding && !binding_args(binding,"gpio 3 和 GPIO1",pins));
    assert(pins[3]==1 && pins[4]==3 && pins[5]==42);
    assert(binding_args(binding,"GPIO3 GPIO10",pins));
    assert(binding_args(binding,"GPIO1",pins));
    cJSON_Delete(binding);
    binding=cJSON_Parse("{\"name\":\"script.bind\",\"slot\":1,\"output\":3}");
    assert(binding_args(binding,"GPIO3",pins));
    cJSON_AddNumberToObject(binding,"safe",0);
    assert(!binding_args(binding,"GPIO3",pins));
    cJSON_AddNumberToObject(binding,"safe",1);
    assert(binding_args(binding,"GPIO3",pins));
    cJSON_Delete(binding);
    binding=cJSON_Parse("{\"name\":\"script.bind\",\"slot\":2,\"pwm\":4}");
    assert(!binding_args(binding,"GPIO4",pins));
    cJSON_Delete(binding);
    binding=cJSON_Parse("{\"name\":\"script.bind\",\"slot\":2,\"clk\":4,\"mosi\":5,\"miso\":6,\"cs\":7}");
    assert(!binding_args(binding,"GPIO4 GPIO5 GPIO6 GPIO7",pins));
    cJSON_Delete(binding);
    const char *wire="<tool>{\"name\":\"script.read\",\"slot\":1}</tool>";
    char output[128]="";
    for (size_t split=0;split<=strlen(wire);split++) {
        stream_t s={.emit=sink,.ctx=output};
        char first[128]={0};
        memcpy(first,wire,split);
        assert(collect(NULL,&s) && collect(first,&s) && collect(wire+split,&s));
        assert(!s.visible && !output[0] && s.tool);
        cJSON *obj=parse(s.tool);
        assert(obj && cJSON_GetArraySize(obj)==2);
        cJSON_Delete(obj);
        free(s.tool);
    }
    stream_t s={.emit=sink,.ctx=output};
    assert(collect("<",&s) && collect("to",&s) && collect("day>你好",&s));
    assert(!strcmp(output,"<today>你好") && !s.tool);
    assert(all_status("script.status",1) && all_status("script.list",1));
    assert(!all_status("script.status",2) && !all_status("script.stop",1));
    const char *mixed="重新查询：\n<tool>{\"name\":\"script.status\"}</tool>";
    output[0]=0;
    for (size_t i=0;i<=strlen(mixed);i++) {
        stream_t m={.emit=sink,.ctx=output,.hold=true};
        char first[128]={0};
        memcpy(first,mixed,i);
        assert(collect(first,&m) && collect(mixed+i,&m));
        assert(!m.visible && !output[0] && m.tool && !parse(m.tool));
        free(m.tool);
    }
    stream_t late={.emit=sink,.ctx=output};
    assert(collect("hello<to",&late) && !collect("ol>",&late));
    assert(!strcmp(output,"hello") && !late.tool);
    char bad[]="<tool>{\"name\":\"script.start\",\"slot\":[]}</tool>";
    char nul[]="<tool>{\"name\":\"a\\u0000b\"}</tool>";
    char extra[]="<tool>{\"name\":\"system.info\"}</tool> more";
    assert(!parse(bad) && !parse(nul) && !parse(extra));
    char huge[TOOL_MAX+1];
    memset(huge,'x',TOOL_MAX);
    huge[TOOL_MAX]=0;
    stream_t t={.emit=sink,.ctx=output};
    assert(collect("<tool>",&t) && collect(huge,&t) && t.overflow && !t.visible);
    free(t.tool);
    puts("Tool wire: split envelopes, plain text, malformed and oversized frames passed");
}
