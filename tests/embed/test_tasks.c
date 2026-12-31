/* Save a loop in one interpreter and continue it in another. */
#include <mobius/mobius.h>
#include <mobius/mobius_plugin.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"Failed %s at %d\n",#x,__LINE__); exit(1); } } while(0)
static MobiusState* load(void) {
    MobiusConfig config = mobius_default_config();
    config.max_worker_threads = 0;
    MobiusState* vm = mobius_new_state(&config);
    CHECK(vm && mobius_init_stdlib(vm)==MOBIUS_OK);
    mobius_enable_checkpoints(vm);
    CHECK(mobius_exec_string(vm,
        "var value = 0\n"
        "func tick(n) {\n"
        "    yield\n"
        "    value = n\n"
        "}\n"
        "func run() {\n"
        "    var i = 1\n"
        "    while (i <= 3) {\n"
        "        tick(i)\n"
        "        i = i + 1\n"
        "    }\n"
        "}\n")==MOBIUS_OK);
    return vm;
}
int main(void) {
    MobiusCheckpoint* cp = NULL;
    for (int i=0; i<=3; i++) {
        MobiusState* vm = load();
        size_t size=0;
        const unsigned char* bytes=mobius_checkpoint_data(cp,&size);
        MobiusTask* task=NULL;
        CHECK(mobius_task_new(vm,"run","test",bytes,size,&task)==MOBIUS_OK);
        mobius_checkpoint_free(cp);
        cp=NULL;
        MobiusTaskStep step;
        CHECK(mobius_task_resume(task,&step)==MOBIUS_OK);
        CHECK(step==(i==3?MOBIUS_TASK_COMPLETED:MOBIUS_TASK_YIELDED));
        mobius_stack_getGlobal(vm,"value");
        CHECK(mobius_stack_asInt64(vm,-1)==i);
        mobius_stack_pop(vm,1);
        if (i<3) {
            CHECK(mobius_task_save(task,&cp)==MOBIUS_OK);
            int line=0;
            CHECK(strcmp(mobius_checkpoint_frame(cp,1,&line),"run")==0 && line==9);
        }
        mobius_task_free(task);
        mobius_free_state(vm);
    }
    puts("host tasks: PASS");
    return 0;
}
