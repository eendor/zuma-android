import shutil, subprocess, tempfile, unittest
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
RUNTIME = ROOT / 'recomp' / 'runtime'

@unittest.skipUnless(shutil.which('gcc'), 'native compiler unavailable')
class MessageQueueTests(unittest.TestCase):
    def test_thread_ownership(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d)
            for name in ('recomp_functions.h','recomp_imports.h'):
                (p/name).write_text('')
            (p/'test.c').write_text(r'''
#include <assert.h>
#include <time.h>
#include "win32_user32.c"
uint8_t *recomp_mem_base;
static uint8_t mem[65536];
bool recomp_trace_imports;
uint32_t recomp_import_enter(const char *s,const Cpu *c){return 0;}
void recomp_import_leave(uint32_t a,uint32_t b){}
void win32_set_last_error(uint32_t e){}
static unsigned calls;
uint32_t recomp_call_guest(Cpu *c,uint32_t target,unsigned argc,const uint32_t *args){
    assert(guest_tid(c)==11);assert(target==0x1234);assert(argc==4);assert(args[0]==MAIN_WINDOW);calls++;return 0x99;
}
static Cpu main_cpu={.esp=0x100,.fs_base=0x1000}, worker={.esp=0x200,.fs_base=0x2000};
static void *send_worker(void *arg){
    recomp_write32(0x204,MAIN_WINDOW);recomp_write32(0x208,0x401);
    imp_user32__SendMessageA(&worker);assert(worker.eax==0x99);return NULL;
}
int main(void){
    recomp_mem_base=mem;recomp_write32(0x1024,11);recomp_write32(0x2024,22);
    g_windows[0]=(WindowRecord){.used=true,.owner_tid=11,.wndproc=0x1234};
    g_windows[1]=(WindowRecord){.used=true,.owner_tid=22,.wndproc=0x5678};
    for(unsigned i=0;i<100;i++){
        assert(post_message(MAIN_WINDOW,0x201,i,0));assert(post_message(MAIN_WINDOW+1,0x400,i,0));
        GuestMessage m;pthread_mutex_lock(&g_queue_lock);
        assert(queue_read(&m,22,0,0,0,true)&&m.hwnd==MAIN_WINDOW+1&&m.wparam==i);
        assert(!queue_read(&m,22,0,0,0,true));
        assert(queue_read(&m,11,0,0,0,false)&&m.wparam==i);
        assert(queue_read(&m,11,0,0,0,true)&&m.message==0x201);
        pthread_mutex_unlock(&g_queue_lock);
    }
    pthread_t t;assert(!pthread_create(&t,NULL,send_worker,NULL));
    pthread_mutex_lock(&g_queue_lock);while(!g_sent_head)pthread_cond_wait(&g_queue_ready,&g_queue_lock);
    assert(!dispatch_sent_locked(&worker));assert(dispatch_sent_locked(&main_cpu));pthread_mutex_unlock(&g_queue_lock);
    pthread_join(t,NULL);assert(calls==1);
    assert(post_thread_message(22,WM_QUIT,0,0));GuestMessage m;
    pthread_mutex_lock(&g_queue_lock);assert(!queue_read(&m,11,0,0,0,true));assert(queue_read(&m,22,0,0,0,true)&&m.message==WM_QUIT);pthread_mutex_unlock(&g_queue_lock);
    return 0;
}
''')
            subprocess.run(['gcc','-std=c11','-O2','-pthread','-I',str(p),'-I',str(RUNTIME),str(p/'test.c'),'-o',str(p/'test.exe')],check=True,timeout=15)
            subprocess.run([str(p/'test.exe')],check=True,timeout=10)
if __name__=='__main__':unittest.main()
