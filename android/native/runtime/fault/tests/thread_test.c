// Actual thread owner, census and signal path. Only module/TSD/track providers
// are fixture-specific; this is not a second scheduler or fake quiesce.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef S2A_UNIT_TEST
#define S2A_UNIT_TEST
#endif
#include <pthread.h>
static int pw_pthread_cond_signal(pthread_cond_t *);
static int pw_pthread_mutex_lock(pthread_mutex_t *);
static int pw_pthread_cond_wait(pthread_cond_t *,pthread_mutex_t *);
static int pw_pthread_cond_timedwait(pthread_cond_t *,pthread_mutex_t *,const struct timespec *);
#define pthread_mutex_lock pw_pthread_mutex_lock
#define pthread_cond_signal pw_pthread_cond_signal
#define pthread_cond_wait pw_pthread_cond_wait
#define pthread_cond_timedwait pw_pthread_cond_timedwait
#include "../../../../../runtime/src/thread.c"
#undef pthread_mutex_lock
#undef pthread_cond_signal
#undef pthread_cond_wait
#undef pthread_cond_timedwait

#include "../../../guest_signal.h"
#include <sys/mman.h>

// 仅本隔离夹具的宿主端点；真实线程/诊断/条件等待/信号实现不替换。
// 本夹具不执行 CreateThread 的游戏入口，不把这些桩编入生产宿主。
int s2a_android_runtime_enter_guest_thread(void){return 0;}
void sw_thread_enter(uint64_t entry,uint64_t arg,uint64_t sp){(void)entry;(void)arg;(void)sp;abort();}
#ifndef S2A_THREAD_SVC_MEM   // thread-svc 程序链真实 svc_mem.c / os.c / plat_android.c / track.c：用真实实现
void s2a_cs_handle_closed(uint32_t kind,uint64_t cookie){(void)kind;(void)cookie;}
void s2a_host_write_hook(uint64_t address,uint64_t length){(void)address;(void)length;}
#endif
void s2a_low_holes(uint64_t *total,uint64_t *largest){*total=0;*largest=0;}
#ifndef S2A_THREAD_SVC_MEM   // thread-svc 程序链真实 svc_mem.c / os.c / plat_android.c / track.c：用真实实现
void *s2a_tail_map(uint64_t len,int user,int prot){(void)len;(void)user;(void)prot;return NULL;}
void s2a_tail_unmap(void *address,uint64_t len,int user){(void)address;(void)len;(void)user;}
#endif
void (*s2a_test_cv_after_release)(void);

void s2a_crash_install(void);
extern void s2a_fault_test_guest_stack(void (*)(void),void *), s2a_thread_test_loop(void *);
extern void s2a_thread_test_fault(void *);
extern char s2a_thread_test_guest_start[],s2a_thread_test_guest_end[];
static int checks;
__attribute__((weak)) void s2a_android_redlog_write(const char *line, size_t n) { (void)line; (void)n; }   // guest_signal.c 的红行落盘出口：run_thread.py 的构建不链 redlog.c，这里给桩；暂停等待那套构建（build_pause_wait_android.py）链 redlog.c，弱符号让位给真的
static void check(int yes,const char *name){++checks;if(!yes){fprintf(stderr,"FAIL %s\n",name);exit(1);}}
#ifndef S2A_THREAD_SVC_MEM   // thread-svc 程序链真实 svc_mem.c / os.c / plat_android.c / track.c：用真实实现
uint64_t plat_now_ns(void){struct timespec ts;clock_gettime(CLOCK_MONOTONIC,&ts);return(uint64_t)ts.tv_sec*1000000000ull+ts.tv_nsec;}
uint64_t now_ns(void){return plat_now_ns();}
int plat_fault_install(int signal,void(*handler)(int,siginfo_t*,void*),unsigned flags){struct sigaction a={0};a.sa_sigaction=handler;a.sa_flags=SA_SIGINFO|(flags&PLAT_FAULT_ONSTACK?SA_ONSTACK:0);sigemptyset(&a.sa_mask);return sigaction(signal,&a,NULL)?errno:0;}
#endif
pthread_key_t g_key18,g_keytls,g_keytlr,g_keygate;
void sw_gate(void){abort();}
char sw_gate_end[4];   // crash.c 栈指针未对齐分派按 [sw_gate, sw_gate_end) 认门（本夹具不走那条路）
int s2a_emul_sp_unaligned(void *u){(void)u;return 0;}   // 同上：不替做，照崩溃处理
uint64_t plat_tsd_base(void){return 0;}
#ifndef S2A_THREAD_SVC_MEM   // thread-svc 程序链真实 svc_mem.c / os.c / plat_android.c / track.c：用真实实现
void *s2a_tlr_alloc(void){return calloc(1,4096);}
void s2a_tlr_free(void *p){free(p);}
uint32_t s2a_mem_tmem_borrow(uint64_t a,uint64_t n,uint32_t p){(void)a;(void)n;(void)p;return 0;}
void s2a_mem_tmem_unborrow(uint64_t a,uint64_t n){(void)a;(void)n;}
void s2a_mem_tmem_close(uint64_t a,uint64_t n){(void)a;(void)n;}
void s2a_mem_codemem_free(void *o){free(o);}
void s2a_cs_thread_exit(uint32_t t){(void)t;}
int s2a_svc_stopping(void){return 0;}
#endif
int plat_tsd_init(void){return 0;}
int plat_tsd_offset(uint32_t key,uint64_t *offset){*offset=(uint64_t)key*8;return 0;}
#ifndef S2A_THREAD_SVC_MEM   // thread-svc 程序链真实 svc_mem.c / os.c / plat_android.c / track.c：用真实实现
int plat_thread_stack_bounds(uintptr_t *lo,uintptr_t *hi){pthread_attr_t a;void*p;size_t n;int e=pthread_getattr_np(pthread_self(),&a);if(e)return e;e=pthread_attr_getstack(&a,&p,&n);pthread_attr_destroy(&a);*lo=(uintptr_t)p;*hi=*lo+n;return e;}
#endif
module_t *module_of(const void *pc){static module_t m; m.base=(void*)s2a_thread_test_guest_start; m.patch_off=s2a_thread_test_guest_end-s2a_thread_test_guest_start; uintptr_t p=(uintptr_t)pc;return p>=(uintptr_t)s2a_thread_test_guest_start&&p<(uintptr_t)s2a_thread_test_guest_end?&m:NULL;}
int s2a_direct_fault(void*a,int w,void*c){(void)a;(void)w;(void)c;return 0;}
struct job{_Atomic uint64_t count,stop;_Atomic int phase,release,touch_active;int mode;thr_t*thread;void *page;size_t page_size;};
static _Thread_local struct job *job;
#ifndef S2A_THREAD_SVC_MEM   // thread-svc 程序链真实 svc_mem.c / os.c / plat_android.c / track.c：用真实实现
int s2a_track_fault_guest(void*a,int w,uint64_t skip){return job&&a==job->page&&w&&!skip?2:0;}
int s2a_track_fault(void*a,int w){(void)a;(void)w;return 0;}
void s2a_track_touch(uint64_t a){
    if(!job||a!=(uintptr_t)job->page)_exit(120);
    stack_t ss;sigaltstack(NULL,&ss);if(ss.ss_flags&SS_ONSTACK)_exit(121);
    if(s2a_android_guest_writers_begin()!=EDEADLK)_exit(122);
    atomic_store(&job->touch_active,1);atomic_store(&job->phase,2);
    while(!atomic_load(&job->release))usleep(100);
    if(mprotect(job->page,job->page_size,PROT_READ|PROT_WRITE))_exit(123);
    atomic_store(&job->touch_active,0);
}
#endif
// 停驻前收尾（s2a_android_guest_host_safepoint_quiesce）：客体线程把读客体内存的活交给一条非客体的宿主线程（图形回放的录制线程拷常量缓冲），
// 停世界不等那条线程。g_rd_go 由客体线程打开 / 收回，g_rd_busy 表示宿主读者此刻正在读；mode 8 的收尾卡住直到 g_q_release。
static _Atomic int g_rd_go, g_rd_busy, g_rd_quit, g_q_release;
// 托管阻塞等待（thread_android.inc __wrap_SystemNative_LowLevelMonitor_*）：本夹具用 pthread 互斥 + 条件变量充当 NativeAOT 的 LowLevelMonitor。
//   mode 12 = 宿主回调里的客体线程持监视器锁、在包装后的 Wait 上阻塞，g_mm_go 置位后醒来出锁、回客体。
struct s2a_managed_monitor { pthread_mutex_t mu; pthread_cond_t cv; };
static struct s2a_managed_monitor g_mm = { PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER };
static _Atomic int g_mm_go, g_mm_in, g_mm_out;
void __real_SystemNative_LowLevelMonitor_Wait(struct s2a_managed_monitor *m) { pthread_cond_wait(&m->cv, &m->mu); }
int32_t __real_SystemNative_LowLevelMonitor_TimedWait(struct s2a_managed_monitor *m, int32_t ms) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += ms / 1000; ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(&m->cv, &m->mu, &ts) == 0;
}
void SystemNative_LowLevelMonitor_Acquire(struct s2a_managed_monitor *m) { pthread_mutex_lock(&m->mu); }
void SystemNative_LowLevelMonitor_Release(struct s2a_managed_monitor *m) { pthread_mutex_unlock(&m->mu); }
void __wrap_SystemNative_LowLevelMonitor_Wait(struct s2a_managed_monitor *m);
static void *async_reader(void *a){(void)a;while(!atomic_load(&g_rd_quit)){if(atomic_load(&g_rd_go)){atomic_store(&g_rd_busy,1);while(atomic_load(&g_rd_go)&&!atomic_load(&g_rd_quit))usleep(50);atomic_store(&g_rd_busy,0);}else usleep(50);}return NULL;}
static void quiesce_reader(void){atomic_store(&g_rd_go,0);while(atomic_load(&g_rd_busy))usleep(50);}   // 收回交出去的读，等它真停
static void quiesce_stuck(void){while(!atomic_load(&g_q_release))usleep(100);}
// 宿主参与者（s2a_android_host_participant_*）：一条非客体的宿主线程，忙时持续「读」（g_hp_rd=1），每圈过一次参与者安全点；
// g_hp_mode 1 = 登记过、正常过安全点；2 = 登记过、忙着卡住不过安全点（直到 g_hp_release）；3 = 没登记的读者（现有窗口的形状）。
static struct s2a_host_participant g_hp = {0, 0, "测试回放线程"};
static _Atomic int g_hp_rd, g_hp_quit, g_hp_mode, g_hp_release; static _Atomic uint64_t g_hp_count;
static _Atomic int g_hp_at = -1;   // 线程已真正进入的模式（各分支做完入口动作后发布）：主线程切模式后等它，不按固定睡多久猜（11-29 负载下 2 ms 不够，门禁红）
// 条件最多等 3 秒（不靠固定 usleep 猜线程切换要多久：同虚拟机里有编译时 CPU 被抢满）
#define WAITC(cond,name) do{uint64_t end_=plat_now_ns()+3000000000ull;while(!(cond)&&plat_now_ns()<end_)usleep(100);check((cond),name);}while(0)
static void *host_participant(void *a){(void)a;
    while(!atomic_load(&g_hp_quit)){
        int mode=atomic_load(&g_hp_mode);
        if(mode==1){s2a_android_host_participant_busy(&g_hp);atomic_store(&g_hp_at,1);for(int k=0;k<20;k++){atomic_store(&g_hp_rd,1);usleep(50);atomic_store(&g_hp_rd,0);s2a_android_host_participant_safepoint(&g_hp);atomic_fetch_add(&g_hp_count,1);}s2a_android_host_participant_idle(&g_hp);}
        else if(mode==2){s2a_android_host_participant_busy(&g_hp);atomic_store(&g_hp_rd,1);atomic_store(&g_hp_at,2);while(!atomic_load(&g_hp_release))usleep(100);atomic_store(&g_hp_rd,0);s2a_android_host_participant_safepoint(&g_hp);s2a_android_host_participant_idle(&g_hp);atomic_store(&g_hp_mode,0);}
        else if(mode==3){atomic_store(&g_hp_rd,1);atomic_store(&g_hp_at,3);usleep(50);atomic_fetch_add(&g_hp_count,1);}
        else{atomic_store(&g_hp_rd,0);atomic_store(&g_hp_at,0);usleep(100);}
    }
    atomic_store(&g_hp_rd,0);return NULL;}
// 宿主锁等待（#2495：NVN 提交锁 g_sub_mu）：持锁者（回放）在宿主安全点停驻时仍持着锁，另一条客体线程等这把锁。
//   mode 9 = 持锁后每圈过安全点；10 = 拿不到先登记宿主安全等待再阻塞（修后形状）；11 = 直接阻塞在锁上（修前形状）
static pthread_mutex_t g_tm = PTHREAD_MUTEX_INITIALIZER; static _Atomic int g_tm_held, g_tm_got;
// 驱动里编管线（nvn_plat_host_block_* → 宿主安全等待）：mode 13 = 登记后忙着编、直到放行（中间先嵌套登记再撤一层，外层须仍有效）；14 = 不登记忙着编（修前形状）
static _Atomic int g_cb_in, g_cb_out;
static void guest_body(void){if(job->mode==4){s2a_thread_test_fault(job->page);atomic_store(&job->phase,3);}s2a_thread_test_loop(job);}
static void *worker(void *arg){job=arg;thr_t*t=calloc(1,sizeof*t);job->thread=t;t->pt=pthread_self();t->started=1;atomic_store(&t->in_svc,1);t->prio=44;t->mask=7;pthread_cond_init(&t->cv,NULL);glock();t->all=g_all;g_all=t;pthread_mutex_unlock(&G);
    thread_bind_host(t); // real entry barrier, TSD + guest TLS initialization
    sw_xstack_thread_init(((uintptr_t)__builtin_frame_address(0)-0x400)&~15ull,0);if(s2a_android_fault_probe())_exit(111);atomic_store(&job->phase,1);
    if(job->mode==1){atomic_store(&t->off_guest,1);while(!atomic_load(&job->release))usleep(100);s2a_core_enter();}
    // mode 15 = 卡在一次服务调用里的宿主回调（#2817：gate.c 进 C# 前 s2a_thread_ipc_now 记下会话句柄 + 命令号）：停世界超时报红要点名这次调用
    else if(job->mode==15){s2a_thread_ipc_now(0x1234,7);atomic_store(&t->off_guest,1);while(!atomic_load(&job->release))usleep(100);s2a_thread_ipc_now(0,0);s2a_core_enter();}
    else if(job->mode==2){glock();while(!atomic_load(&job->release))thread_condition_wait(t,&t->cv,NULL);pthread_mutex_unlock(&G);atomic_store(&job->phase,3);}
    // 宿主回调里阻塞在托管等待上。等待期间屏蔽停车信号：bionic 的条件等待被 SIGURG 打断会假醒、经包装收尾停驻确认（第二道），
    //   有的 C 库（如 musl）信号后自动续等不返回；屏蔽后只剩「登记安全等待」这一道，用例专测它
    else if(job->mode==12){atomic_store(&t->off_guest,1);sigset_t urg,old;sigemptyset(&urg);sigaddset(&urg,SIGURG);pthread_sigmask(SIG_BLOCK,&urg,&old);pthread_mutex_lock(&g_mm.mu);atomic_store(&g_mm_in,1);while(!atomic_load(&g_mm_go))__wrap_SystemNative_LowLevelMonitor_Wait(&g_mm);atomic_store(&g_mm_out,1);pthread_mutex_unlock(&g_mm.mu);pthread_sigmask(SIG_SETMASK,&old,NULL);s2a_core_enter();}
    else if(job->mode==6){while(!atomic_load(&job->release)){s2a_android_guest_host_safepoint();atomic_fetch_add(&job->count,1);}} // 宿主侧长工作：每圈过一次自愿安全点
    else if (job->mode == 7) {
        const _Atomic unsigned *epoch = s2a_android_guest_host_safepoint_epoch_ptr();
        while (!atomic_load(&job->release)) {
            atomic_store(&g_rd_go, 1);
            usleep(200);
            if (atomic_load_explicit(epoch, memory_order_relaxed))
                s2a_android_guest_host_safepoint_quiesce(quiesce_reader);
            atomic_fetch_add(&job->count, 1);
        }
        atomic_store(&g_rd_go, 0);
    }
    else if(job->mode==8){while(!atomic_load(&job->release)){s2a_android_guest_host_safepoint_quiesce(quiesce_stuck);atomic_fetch_add(&job->count,1);usleep(100);}} // 收尾卡住
    else if(job->mode==9){pthread_mutex_lock(&g_tm);atomic_store(&g_tm_held,1);while(!atomic_load(&job->release)){s2a_android_guest_host_safepoint();atomic_fetch_add(&job->count,1);usleep(100);}atomic_store(&g_tm_held,0);pthread_mutex_unlock(&g_tm);}
    else if(job->mode==10){if(pthread_mutex_trylock(&g_tm)){s2a_android_guest_host_wait_begin();pthread_mutex_lock(&g_tm);s2a_android_guest_host_wait_end();}atomic_store(&g_tm_got,1);pthread_mutex_unlock(&g_tm);}
    else if(job->mode==11){pthread_mutex_lock(&g_tm);atomic_store(&g_tm_got,1);pthread_mutex_unlock(&g_tm);}
    else if(job->mode==13){s2a_android_guest_host_wait_begin();s2a_android_guest_host_wait_begin();s2a_android_guest_host_wait_end();atomic_store(&g_cb_in,1);while(!atomic_load(&job->release))atomic_fetch_add(&job->count,1);s2a_android_guest_host_wait_end();atomic_store(&g_cb_out,1);}
    else if(job->mode==14){atomic_store(&g_cb_in,1);while(!atomic_load(&job->release))atomic_fetch_add(&job->count,1);atomic_store(&g_cb_out,1);}
    else if(job->mode==5){while(!atomic_load(&job->release))usleep(100);glock();t->closed=1;pthread_mutex_unlock(&G);thread_exit(t);}
    else if(job->mode==3){glock();atomic_store(&job->phase,2);while(!atomic_load(&job->release))usleep(100);pthread_mutex_unlock(&G);android_vm_barrier(t);}
    if(job->mode==4){job->page_size=(size_t)sysconf(_SC_PAGESIZE);job->page=mmap(NULL,job->page_size,PROT_READ,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);}
    svc_exit(t);atomic_store(&job->phase,3);size_t n=1<<20;void*stack=mmap(NULL,n,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);s2a_fault_test_guest_stack(guest_body,(char*)stack+n);munmap(stack,n);if(job->page)munmap(job->page,job->page_size);
    core_release(t);s2a_tlr_free(t->tlr);t->tlr=NULL;s2a_android_fault_thread_fini();sw_xstack_thread_fini();s2a_android_altstack_free();glock();t->exited=1;t->closed=1;pthread_setspecific(g_keythr,NULL);thr_free(t);pthread_mutex_unlock(&G);atomic_store(&job->phase,4);return NULL;}
static void until(_Atomic int*s,int want){uint64_t end=plat_now_ns()+3000000000ull;while(atomic_load(s)!=want){if(plat_now_ns()>end){fprintf(stderr,"timeout phase %d expected %d\n",atomic_load(s),want);exit(1);}usleep(100);}}
static pthread_t start(struct job*j,int mode){memset(j,0,sizeof*j);j->mode=mode;pthread_t p;check(!pthread_create(&p,NULL,worker,j),"create worker");until(&j->phase,mode==3||mode==4?2:mode?1:3);return p;}
static void stop(struct job*j,pthread_t p){atomic_store(&j->stop,1);check(!pthread_join(p,NULL),"worker joins");}
static void *release_later(void*a){struct job*j=a;usleep(50000);atomic_store(&j->release,1);return NULL;}
// 收局进度的名册快照：epoch 进行中、名册锁空出来的那一拍读到（最多重试 30 ms）
static char described[512];
static void *describe_later(void*a){(void)a;usleep(15000);for(int i=0;i<150;i++){s2a_android_guest_writers_describe(described,sizeof described);if(!strstr(described,"名册锁被占用"))break;usleep(200);}return NULL;}
static void claimed_handler(int s){(void)s;}
static int pw_epoch_parked(thr_t *t) {unsigned e=atomic_load(&android_vm_epoch);return e && atomic_load(&t->vm_ack)==e;}
static int pw_epoch_begin(void) { return s2a_android_guest_writers_begin(); }
static void pw_epoch_end(void) { s2a_android_guest_writers_end(); }
#include "pause_wait_test.inc"
// 通过真实 SVC32 和原生条件等待观察请求生命周期；不带暂停修复。
struct diag_job {
    _Atomic int ready, run, stop, ordinary;
    thr_t *thread;
    uint32_t event;
};
static void diag_until(_Atomic int *state, int value) {
    uint64_t end=plat_now_ns()+3000000000ull;
    while(atomic_load(state)!=value && plat_now_ns()<end) usleep(100);
    check(atomic_load(state)==value,"diagnostic worker bounded handshake");
}
static void *diag_worker(void *arg) {
    struct diag_job *d=arg;
    s2a_thread_main_init();
    d->thread=cur();
    sw_xstack_thread_init(((uintptr_t)__builtin_frame_address(0)-0x400)&~15ull,0);
    check(!s2a_android_fault_probe(),"diagnostic worker fault probe");
    atomic_store(&d->ready,1);
    uint64_t r[31]={0,(uintptr_t)&d->event,1,(uint64_t)-1};
    svc_thread(0x18,r);
    check(!r[0],"diagnostic infinite waiter released by event");
    atomic_store(&d->run,1);
    while(!atomic_load(&d->stop)) {
        if(atomic_load(&d->ordinary)==1) {
            atomic_store(&d->ordinary,0);
            glock();
            for(int i=0;i<4;i++) {
                struct timespec dl;
                clock_gettime(CLOCK_REALTIME,&dl);
                dl.tv_nsec+=1000000;
                if(dl.tv_nsec>=1000000000){dl.tv_sec++;dl.tv_nsec-=1000000000;}
                check(thread_condition_wait(d->thread,&d->thread->cv,&dl)==ETIMEDOUT,
                      "ordinary diagnostic wait actually times out");
            }
            pthread_mutex_unlock(&G);
            atomic_store(&d->ordinary,2);
        }
        uint64_t sleep[31]={0};
        svc_thread(0x0b,sleep);
    }
    core_release(d->thread);
    s2a_tlr_free(d->thread->tlr);d->thread->tlr=NULL;
    s2a_android_fault_thread_fini();sw_xstack_thread_fini();s2a_android_altstack_free();
    glock();
    thr_t *t=d->thread;
    for(thr_t **q=&g_all;*q;q=&(*q)->all) if(*q==t){*q=t->all;break;}
    h_free(h_idx(t->handle));
    pthread_setspecific(g_keythr,NULL);
    pthread_mutex_unlock(&G);
    pthread_cond_destroy(&t->cv);free(t);
    return NULL;
}
// 持 G 调：第 i 条诊断记录（先是已打出的历史，再是环里还没打出的）；共 wd_total() 条
static size_t wd_total(void){return g_wd_test_hist_n+g_wd_used;}
static wait_diag_record_t *wd_at(size_t i){return i<g_wd_test_hist_n?&g_wd_test_hist[i]:&g_wd[(g_wd_read+i-g_wd_test_hist_n)%WD_CAP];}
static void diag_no_old_request(size_t from,uint64_t request) {
    glock();
    for(size_t i=from;i<wd_total();i++)
        check(!((wd_at(i)->event==11||wd_at(i)->event==14)&&wd_at(i)->request==request),
              "completed request cannot own later park or condition");
    pthread_mutex_unlock(&G);
}
static int diag_mode(void) {
    check(wait_diag_on(),"diagnostic mode explicitly enabled");
    s2a_thread_main_init();thr_t *caller=cur();
    uint32_t read,write;uint64_t event=s2a_event_create(&read,&write);
    struct diag_job d={.event=read};pthread_t worker_thread;
    check(!pthread_create(&worker_thread,NULL,diag_worker,&d),"diagnostic worker create");
    diag_until(&d.ready,1);
    uint64_t end=plat_now_ns()+3000000000ull;
    int blocked=0;
    do {glock();blocked=d.thread->wkind==4&&d.thread->vm_wait_safe;pthread_mutex_unlock(&G);
        if(!blocked)usleep(100);
    } while(!blocked&&plat_now_ns()<end);
    check(blocked,"diagnostic target really blocked in infinite SVC18");
    uint64_t caller_id=caller->id,target_id=d.thread->id;
    uint64_t r[31]={d.thread->handle,1};
    svc_thread(0x32,r);
    // 目标阻塞在系统调用等待里（G 已放、出不了 SVC）：同 Horizon（Ryujinx KThread.SetActivity）当场停在门帧、立刻成功，不等它自己确认、不 2 秒超时。
    //   判返回码：目标无限等着、没人叫醒，等它确认只会走到 2 秒超时（R_TIMEOUT ≠ 0）；不另卡墙钟（原判 < 1 秒，进程被停顿就假红）
    check(r[0]==0,
          "diagnostic pause of a thread blocked in SVC wait acknowledges at once");
    glock();
    uint64_t request=g_pd_request;
    check(d.thread->trace_pause==request,"acknowledged pause keeps its diagnostic request");
    int ev9=0,ev10=0,ev12=0,ev13=0;unsigned seen=0,native=0;
    for(size_t i=0;i<wd_total();i++) {
        wait_diag_record_t *v=wd_at(i);
        if(v->request!=request)continue;
        if(v->event==9){ev9++;check(v->source_tid==caller_id&&v->object==target_id,
                                  "SVC32 begin caller and target pair");}
        if(v->event==10){ev10++;check(v->deadline_mono>v->mono,"pause has actual deadline");
            seen=v->signal_seen;native=v->signal_native;}
        if(v->event==12){ev12++;check(v->result==0,"pause end records success");
            check(v->signal_seen>=seen&&v->signal_native>=native,"signal counters monotonic");}
        if(v->event==13){ev13++;check(v->source_tid==caller_id&&v->object==target_id&&v->result==0,
                                    "SVC32 final request caller target success pair");}
    }
    check(ev9==1&&ev10==1&&ev12==1&&ev13==1,"SVC32 diagnostic records complete");
    pthread_mutex_unlock(&G);
    r[0]=d.thread->handle;r[1]=0;svc_thread(0x32,r);check(!r[0],"diagnostic first unpause succeeds");
    glock();check(!d.thread->trace_pause&&!d.thread->trace_pause_conditions,"first unpause invalidates diagnostic request");
    size_t after_timeout=wd_total();
    uint64_t suppressed=g_wd_pause_cond_suppressed;
    pthread_mutex_unlock(&G);
    s2a_event_signal(event);diag_until(&d.run,1);
    atomic_store(&d.ordinary,1);diag_until(&d.ordinary,2);
    diag_no_old_request(after_timeout,request);
    glock();check(g_wd_pause_cond_suppressed==suppressed,"suppressed stable after timeout");
    pthread_mutex_unlock(&G);
    r[0]=d.thread->handle;r[1]=1;svc_thread(0x32,r);
    check(!r[0],"diagnostic second pause acknowledges at actual SVC boundary");
    glock();uint64_t second=d.thread->trace_pause;
    check(second>request,"new pause has new request");
    pthread_mutex_unlock(&G);
    // 唤醒真实 pause_park 的 pthread 等待，目标仍在有效 pause 内重新等待。
    for(int i=0;i<4;i++) {
        glock();unsigned previous=d.thread->trace_pause_conditions;
        pthread_cond_broadcast(&g_pause_cv);pthread_mutex_unlock(&G);
        end=plat_now_ns()+3000000000ull;int returned=0;
        do {glock();returned=d.thread->trace_pause_conditions>previous;pthread_mutex_unlock(&G);
            if(!returned)usleep(100);
        } while(!returned&&plat_now_ns()<end);
        check(returned,"actual pause condition return observed");
    }
    glock();check(g_wd_pause_cond_suppressed>suppressed,"suppressed grows during valid request");
    pthread_mutex_unlock(&G);
    r[0]=d.thread->handle;r[1]=0;svc_thread(0x32,r);check(!r[0],"diagnostic unpause succeeds");
    glock();check(!d.thread->trace_pause&&!d.thread->trace_pause_conditions,
                  "unpause invalidates diagnostic request");
    size_t after_unpause=wd_total();suppressed=g_wd_pause_cond_suppressed;
    pthread_mutex_unlock(&G);
    atomic_store(&d.ordinary,1);diag_until(&d.ordinary,2);
    s2a_guest_freeze(1);
    end=plat_now_ns()+3000000000ull;
    while(!atomic_load_explicit(&d.thread->paused_ack,memory_order_acquire)&&plat_now_ns()<end)usleep(100);
    check(atomic_load_explicit(&d.thread->paused_ack,memory_order_acquire),"actual later g_frz boundary reached");
    s2a_guest_freeze(0);
    diag_no_old_request(after_unpause,second);
    glock();check(g_wd_pause_cond_suppressed==suppressed,"suppressed stable after unpause");
    pthread_mutex_unlock(&G);
    atomic_store(&d.stop,1);check(!pthread_join(worker_thread,NULL),"diagnostic worker joins");
    s2a_wait_diag_report();
    uint64_t c[31]={read};svc_thread(0x16,c);c[0]=write;svc_thread(0x16,c);s2a_event_release(event);
    printf("PASS %d Android-branch diagnostic checks\n",checks);
    return 0;
}

#ifdef S2A_THREAD_SVC_MEM
// callback-stuck-release（run_thread.py 另编的 thread-svc 程序，加链 svc_mem.c 等真实内存 SVC 源）：
//   宿主回调卡在一次服务调用里（mode 15，s2a_thread_ipc_now 登记）10 s 不回来，另一条线程走真实 svc_mem 0x2D。
//   页被 NVN 长寿别名引用（真实入口 s2a_mem_backing_alias_ref）→ 0x2D 走全体停稳：每轮 2 s 到期放开全体、不限次重试，
//   卡住期间不完成、映射不动；回调放行后完成、结果 0、映射已解除，进程不 abort。旧逻辑（4 轮后 die）在 ~8 s 时 abort。
int svc_mem(int,uint64_t*,uint64_t);
S2A_TEST_MOD_TABLE(64); int g_nmod;   // 装载器模块表（svc_mem.c / gate.c 引用；本夹具不装模块，同 writers_gate_test.c）
void s2a_host_shutdown(const char*w){(void)w;abort();}
void s2a_mem_test_setup(uint64_t,uint64_t,uint64_t,uint64_t,void*,uint64_t);
void s2a_mem_test_sysres(uint64_t,uint64_t);
int s2a_mem_backing_alias_ref(uint64_t,uint64_t);
void s2a_mem_backing_alias_unref(uint64_t,uint64_t);
int s2a_mem_mapped(uint64_t,uint64_t);
int plat_vm_reserve(size_t,size_t,uint64_t,void**);
int s2a_android_tracking_vm_prepare(void);
int s2a_track_runtime_prepare(void);
static uint8_t *svc_target;static _Atomic int svc_done;static uint64_t svc_result;
static void svc_setup(void){
    void *window=NULL;check(!plat_vm_reserve(16u<<20,2u<<20,1ull<<39,&window),"real reserved window");svc_target=(uint8_t*)window+0x400000;
    s2a_mem_test_setup((uintptr_t)svc_target,0x200000,(uintptr_t)window,16u<<20,(uint8_t*)window+0x800000,0);s2a_mem_test_sysres(0x4000,0x200000);
    s2a_layout *layout=(s2a_layout*)(uintptr_t)s2a_layout_get();layout->tlsio_base=(uintptr_t)window+0xc00000;layout->tlsio_size=0x40000;   // 真实 s2a_tlr_alloc 从 TLS/IO 区分 TLR（同 writers_gate_test.c）
    check(!s2a_android_tracking_vm_prepare()&&!s2a_track_runtime_prepare(),"real tracker and VM hooks");
}
static void *svc_unmap(void*a){(void)a;uint64_t regs[32]={(uintptr_t)svc_target,0x4000,0};svc_mem(0x2D,regs,0);svc_result=regs[0];atomic_store(&svc_done,1);return NULL;}
static int callback_stuck_release(void){
    uint64_t regs[32]={(uintptr_t)svc_target,0x4000,0};svc_mem(0x2C,regs,0);check(regs[0]==0,"real 0x2C maps the target");
    check(s2a_mem_mapped((uintptr_t)svc_target,0x4000),"target mapped before 0x2D");svc_target[7]=0x32;
    check(s2a_mem_backing_alias_ref((uintptr_t)svc_target,0x4000)==1,"NVN alias ref makes 0x2D a full quiesce");
    struct job j;pthread_t p=start(&j,15),u;check(!pthread_create(&u,NULL,svc_unmap,NULL),"0x2D thread");
    usleep(10000000);
    check(!atomic_load(&svc_done),"0x2D cannot complete while the callback is stuck in the service call");
    check(s2a_mem_mapped((uintptr_t)svc_target,0x4000),"target stays mapped while the callback is stuck");
    atomic_store(&j.release,1);
    uint64_t end=plat_now_ns()+5000000000ull;while(!atomic_load(&svc_done)&&plat_now_ns()<end)usleep(1000);
    check(atomic_load(&svc_done),"0x2D completes after the stuck callback is released");check(!pthread_join(u,NULL),"0x2D thread joins");
    check(svc_result==0,"0x2D result 0");check(!s2a_mem_mapped((uintptr_t)svc_target,0x4000),"unmap applied after release");
    s2a_mem_backing_alias_unref((uintptr_t)svc_target,0x4000);until(&j.phase,3);stop(&j,p);
    printf("PASS callback-stuck-release: 0x2D retried past the old 4-round cap and completed after release (%d checks)\n",checks);return 0;
}
#endif
static int thread_modes(int argc,char**argv){setenv("S2A_CORES",argc>1&&!strcmp(argv[1],"cores")?"1":"0",1);
#ifdef S2A_THREAD_SVC_MEM
    if(argc>1&&!strcmp(argv[1],"callback-stuck-release"))svc_setup();
#endif
    if(argc>1&&!strcmp(argv[1],"claimed-signal")){signal(SIGURG,claimed_handler);check(s2a_android_guest_writers_init()==EBUSY,"claimed SIGURG rejected");check(!s2a_android_guest_writers_ready(),"claimed not ready");return 0;}
    check(!pthread_key_create(&g_key18,NULL)&&!pthread_key_create(&g_keytls,NULL)&&!pthread_key_create(&g_keytlr,NULL)&&!pthread_key_create(&g_keygate,NULL),"fixture guest TLS keys");
    check(!s2a_android_guest_writers_ready(),"not ready before install");check(!s2a_android_guest_writers_init(),"real install");check(s2a_android_guest_writers_ready(),"installed ready");s2a_crash_install();
    if(argc>1&&!strcmp(argv[1],"diag"))return diag_mode();
    if(argc>1&&!strcmp(argv[1],"ipc-stuck")){struct job j;pthread_t p=start(&j,15);check(s2a_android_guest_writers_begin()==ETIMEDOUT,"callback stuck in a service call times out the epoch");atomic_store(&j.release,1);until(&j.phase,3);stop(&j,p);return 0;}
#ifdef S2A_THREAD_SVC_MEM
    if(argc>1&&!strcmp(argv[1],"callback-stuck-release"))return callback_stuck_release();
#endif
    if(argc>1&&!strcmp(argv[1],"pause-waits")) {s2a_thread_main_init();return pause_wait_suite();}
    if(argc>1&&!strcmp(argv[1],"deadline-scope")) {s2a_thread_main_init();return pw_scope_suite();}
    if(argc>1&&!strcmp(argv[1],"pause-vm-orders")) {s2a_thread_main_init();return pw_vm_orders_suite();}
    struct job spinning;pthread_t spin=start(&spinning,0);uint64_t before;
    for(int i=0;i<16;i++){check(!s2a_android_guest_writers_begin(),"guest PC quiesces");before=atomic_load(&spinning.count);usleep(2000);check(before==atomic_load(&spinning.count),"guest writes stopped");check(s2a_android_guest_writers_begin()==EDEADLK,"nested rejected");s2a_android_guest_writers_end();}
    before=atomic_load(&spinning.count);usleep(10000);check(atomic_load(&spinning.count)>before,"guest resumes");
    check(!thr_pause(spinning.thread),"actual SetThreadActivity pause");before=atomic_load(&spinning.count);usleep(2000);check(before==atomic_load(&spinning.count),"paused guest stopped");
    uint8_t context[0x320];thr_context3(spinning.thread,context);uint64_t pc;memcpy(&pc,context+0x100,8);check(pc>=(uintptr_t)s2a_thread_test_guest_start&&pc<(uintptr_t)s2a_thread_test_guest_end,"actual paused context PC");for(int repeat=0;repeat<1000;repeat++){check(!thr_unpause(spinning.thread),"rapid resume");check(!thr_pause(spinning.thread),"rapid pause");check(spinning.thread->pmach==1,"rapid resume/pause keeps async context");thr_context3(spinning.thread,context);memcpy(&pc,context+0x100,8);check(pc>=(uintptr_t)s2a_thread_test_guest_start&&pc<(uintptr_t)s2a_thread_test_guest_end,"rapid pause exports actual guest PC");}check(!thr_unpause(spinning.thread),"resume activity");
    s2a_android_guest_writers_describe(described,sizeof described);check(!strcmp(described,"没有进行中的 writer epoch"),"describe without epoch");
    struct job callback;pthread_t cb=start(&callback,1),releaser,describer;check(!pthread_create(&releaser,NULL,release_later,&callback),"release helper");check(!pthread_create(&describer,NULL,describe_later,NULL),"describe helper");uint64_t begin=plat_now_ns();check(!s2a_android_guest_writers_begin(),"drain native callback");check(plat_now_ns()-begin>=30000000,"off_guest is not quiescence");pthread_join(describer,NULL);check(strstr(described,"在宿主侧回调里")&&strstr(described,"未停稳 1 /"),"describe names the callback writer");check(atomic_load(&callback.phase)==1,"callback return parks");s2a_android_guest_writers_end();pthread_join(releaser,NULL);until(&callback.phase,3);stop(&callback,cb);
    struct job touching;pthread_t touch=start(&touching,4);check(atomic_load(&touching.touch_active),"real Touch began");check(!pthread_create(&releaser,NULL,release_later,&touching),"touch release helper");begin=plat_now_ns();check(!s2a_android_guest_writers_begin(),"actual fault Touch drains");check(plat_now_ns()-begin>=30000000&&!atomic_load(&touching.touch_active),"no active Touch at quiescence");check(atomic_load(&touching.phase)==2,"Touch retry cannot escape epoch");s2a_android_guest_writers_end();pthread_join(releaser,NULL);until(&touching.phase,3);stop(&touching,touch);
    struct job waiter;pthread_t wait=start(&waiter,2);usleep(10000);check(!s2a_android_guest_writers_begin(),"condition wait safe");atomic_store(&waiter.release,1);glock();pthread_cond_signal(&waiter.thread->cv);pthread_mutex_unlock(&G);usleep(5000);check(atomic_load(&waiter.phase)==1,"woken waiter cannot escape");s2a_android_guest_writers_end();until(&waiter.phase,3);stop(&waiter,wait);
    // 宿主侧长工作（图形回放一次提交）不回客体也能被停世界越过：安全点停驻 → 事务期间不前进 → 结束后继续
    struct job hostloop;pthread_t host=start(&hostloop,6);usleep(2000);check(!s2a_android_guest_writers_begin(),"host safepoint quiesces");before=atomic_load(&hostloop.count);usleep(5000);check(before==atomic_load(&hostloop.count),"host loop parked in epoch");s2a_android_guest_writers_end();usleep(5000);check(atomic_load(&hostloop.count)>before,"host loop resumes after epoch");atomic_store(&hostloop.release,1);until(&hostloop.phase,3);stop(&hostloop,host);
    // 以下停世界判返回码：成功 = 0（census 齐了）、到点放弃 = ETIMEDOUT（返回它本身就是有界）。不再卡「0.5 s / 2.5 s 内」的墙钟上限
    //   （进程被停顿几秒就假红）；真卡死由 main 的 alarm(30) 与 run_thread.py 的 30 秒上限收场。
    // 只串行事务（0x02 / 0x2C 空页增页 / 0x2D 无引用解除）发起方不等任何线程确认：宿主安全点直接过、不白等这笔事务；
    //   升级成全体停稳（writers_quiesce）后照常停驻，点名在预算内等齐，事务结束后继续。
    {struct job sl;pthread_t slt=start(&sl,6);usleep(2000);check(!s2a_android_guest_writers_begin_serial(),"serial-only epoch begins");usleep(5000);before=atomic_load(&sl.count);usleep(5000);check(atomic_load(&sl.count)>before,"host loop keeps running in serial-only epoch");   // 先等 5 ms 再取基准：发布时恰好刚过安全点的那一圈还会再加一次计数，不能算「没停」
     int up=s2a_android_guest_writers_quiesce();check(!up,"serial-only epoch upgrades to full quiesce");
     if(!up){before=atomic_load(&sl.count);usleep(5000);check(before==atomic_load(&sl.count),"host loop parked after upgrade");s2a_android_guest_writers_end();usleep(5000);check(atomic_load(&sl.count)>before,"host loop resumes after upgraded epoch");}
     atomic_store(&sl.release,1);until(&sl.phase,3);stop(&sl,slt);}
    // 宿主回调里的客体线程卡在托管等待（WaitHandle.WaitOne）上：已登记安全等待，全体停稳不等它；事务期间被唤醒先放监视器锁再停驻（别的线程此刻能拿到锁），事务结束后出锁继续。
    {struct job mw;pthread_t mwt=start(&mw,12);until(&g_mm_in,1);usleep(2000);int bw=s2a_android_guest_writers_begin();check(!bw,"managed wait quiesces");
     pthread_mutex_lock(&g_mm.mu);atomic_store(&g_mm_go,1);pthread_cond_signal(&g_mm.cv);pthread_mutex_unlock(&g_mm.mu);usleep(5000);check(!atomic_load(&g_mm_out),"woken managed waiter parks in epoch");
     int fr=pthread_mutex_trylock(&g_mm.mu);check(!fr,"monitor free while managed waiter parked");if(!fr)pthread_mutex_unlock(&g_mm.mu);
     if(!bw)s2a_android_guest_writers_end();until(&g_mm_out,1);stop(&mw,mwt);}
    // 持锁者停在安全点、另一客体线程等同一把宿主锁：等锁者登记安全等待 → 停世界完成、放锁后照常拿到；直接阻塞在锁上 → 停世界按预算超时（#2495 现场形状）
    {atomic_store(&g_tm_got,0);struct job holder,lw;pthread_t ht=start(&holder,9);WAITC(atomic_load(&g_tm_held),"lock holder holds");
     pthread_t lt=start(&lw,10);usleep(5000);check(!atomic_load(&g_tm_got),"lock waiter blocked");
     check(!s2a_android_guest_writers_begin(),"lock waiter in host wait quiesces");before=atomic_load(&holder.count);usleep(3000);check(before==atomic_load(&holder.count),"lock holder parked in epoch");s2a_android_guest_writers_end();
     atomic_store(&holder.release,1);WAITC(atomic_load(&g_tm_got),"lock waiter acquires after holder releases");until(&holder.phase,3);until(&lw.phase,3);stop(&holder,ht);stop(&lw,lt);
     atomic_store(&g_tm_got,0);ht=start(&holder,9);WAITC(atomic_load(&g_tm_held),"lock holder holds again");lt=start(&lw,11);usleep(5000);
     check(s2a_android_guest_writers_begin()==ETIMEDOUT,"plain lock waiter times out the epoch");check(!atomic_load(&android_vm_epoch),"plain lock waiter cancel clears epoch");
     atomic_store(&holder.release,1);WAITC(atomic_load(&g_tm_got),"plain lock waiter acquires after release");until(&holder.phase,3);until(&lw.phase,3);stop(&holder,ht);stop(&lw,lt);}
    // 驱动编一条管线超过 2 秒停稳预算（1s 局现场：线程在 nvn_gpu_cpipe_get 里，2 秒到期整局主动中止）：登记过宿主阻塞段 → 停世界 0.5 秒内完成、
    //   事务持续到编译超过预算也不撤；编完撤销登记时事务还在 → 停到事务结束才继续。没登记 → 按预算超时（修前形状）
    {struct job cb;atomic_store(&g_cb_in,0);atomic_store(&g_cb_out,0);pthread_t cbt=start(&cb,13);WAITC(atomic_load(&g_cb_in),"compiling thread in host block");
     int bw=s2a_android_guest_writers_begin();check(!bw,"compiling thread quiesces (nested inner end keeps outer)");
     uint64_t c0=atomic_load(&cb.count);usleep(2200000);check(atomic_load(&cb.count)>c0,"compile keeps running in epoch past the 2 s budget");check(atomic_load(&android_vm_epoch)!=0,"epoch survives the long compile");
     atomic_store(&cb.release,1);usleep(5000);check(!atomic_load(&g_cb_out),"finished compile parks in epoch");
     if(!bw)s2a_android_guest_writers_end();WAITC(atomic_load(&g_cb_out),"compile resumes after epoch");until(&cb.phase,3);stop(&cb,cbt);
     atomic_store(&g_cb_in,0);atomic_store(&g_cb_out,0);cbt=start(&cb,14);WAITC(atomic_load(&g_cb_in),"unregistered compile running");
     check(s2a_android_guest_writers_begin()==ETIMEDOUT,"unregistered compile times out the epoch");check(!atomic_load(&android_vm_epoch),"unregistered compile cancel clears epoch");
     atomic_store(&cb.release,1);WAITC(atomic_load(&g_cb_out),"unregistered compile finishes");until(&cb.phase,3);stop(&cb,cbt);}
    // 停驻前收尾：① 不带收尾的安全点停驻时，交出去的宿主读者照样在读（现有窗口：录制线程拷常量缓冲）；② 带收尾时停世界期间没有读者在读、事务结束后恢复；
    //   ③ 收尾卡住：本线程不确认，停世界按预算超时（不死锁），放开后线程照常前进。
    {check(s2a_android_guest_host_safepoint_epoch_ptr()==&android_vm_epoch,"safepoint poll observes the real writer epoch");
     pthread_t rd;check(!pthread_create(&rd,NULL,async_reader,NULL),"async reader");
     struct job plain;pthread_t pl=start(&plain,6);atomic_store(&g_rd_go,1);WAITC(atomic_load(&g_rd_busy)==1,"async reader started");check(!s2a_android_guest_writers_begin(),"plain safepoint quiesces");usleep(3000);check(atomic_load(&g_rd_busy)==1,"plain safepoint leaves the async reader reading during the epoch");s2a_android_guest_writers_end();atomic_store(&g_rd_go,0);atomic_store(&plain.release,1);until(&plain.phase,3);stop(&plain,pl);
     struct job q;pthread_t qt=start(&q,7);usleep(3000);check(!s2a_android_guest_writers_begin(),"quiesce safepoint quiesces");for(int i=0;i<20;i++){check(atomic_load(&g_rd_busy)==0,"no async reader during the epoch");usleep(250);}before=atomic_load(&q.count);s2a_android_guest_writers_end();WAITC(atomic_load(&q.count)>before,"quiesce loop resumes after epoch");atomic_store(&q.release,1);until(&q.phase,3);stop(&q,qt);
     atomic_store(&g_q_release,0);struct job sq;pthread_t st=start(&sq,8);usleep(2000);check(s2a_android_guest_writers_begin()==ETIMEDOUT,"stuck quiesce times out the epoch");check(!atomic_load(&android_vm_epoch),"stuck quiesce cancel clears epoch");atomic_store(&g_q_release,1);before=atomic_load(&sq.count);WAITC(atomic_load(&sq.count)>before,"released quiesce loop continues");atomic_store(&sq.release,1);until(&sq.phase,3);stop(&sq,st);
     atomic_store(&g_rd_quit,1);pthread_join(rd,NULL);}
    // 宿主参与者：① 登记了、空闲：不挡停世界；② 登记了、忙着照常过安全点：停世界期间没在读、结束后继续；
    //   ③ 没登记的读者（现有窗口的形状）：停世界期间照样在读；④ 登记了、忙着卡住：停世界按预算超时（不死锁），放开后照常。
    {pthread_t hp;check(!s2a_android_host_participant_register(&g_hp),"register host participant");check(!pthread_create(&hp,NULL,host_participant,NULL),"host participant thread");
     atomic_store(&g_hp_mode,0);WAITC(atomic_load(&g_hp_at)==0,"host participant idle");check(!s2a_android_guest_writers_begin(),"idle host participant does not block");s2a_android_guest_writers_end();
     atomic_store(&g_hp_mode,1);WAITC(atomic_load(&g_hp_at)==1,"host participant busy");check(!s2a_android_guest_writers_begin(),"busy host participant quiesces");uint64_t hc=atomic_load(&g_hp_count);for(int i=0;i<20;i++){check(atomic_load(&g_hp_rd)==0,"no host participant read during the epoch");usleep(250);}check(atomic_load(&g_hp_count)==hc,"host participant parked in epoch");s2a_android_guest_writers_end();WAITC(atomic_load(&g_hp_count)>hc,"host participant resumes after epoch");
     s2a_android_host_participant_unregister(&g_hp);atomic_store(&g_hp_mode,3);WAITC(atomic_load(&g_hp_at)==3,"unregistered reader reading");check(!s2a_android_guest_writers_begin(),"unregistered reader does not block");check(atomic_load(&g_hp_rd)==1,"unregistered reader keeps reading during the epoch");s2a_android_guest_writers_end();
     atomic_store(&g_hp_mode,0);WAITC(atomic_load(&g_hp_at)==0,"host participant idle again");check(!s2a_android_host_participant_register(&g_hp),"re-register host participant");atomic_store(&g_hp_release,0);atomic_store(&g_hp_mode,2);WAITC(atomic_load(&g_hp_at)==2,"host participant stuck busy");
     check(s2a_android_guest_writers_begin()==ETIMEDOUT,"stuck host participant times out the epoch");check(!atomic_load(&android_vm_epoch),"stuck host participant cancel clears epoch");
     atomic_store(&g_hp_release,1);WAITC(atomic_load(&g_hp_mode)==0,"released host participant continues");
     s2a_android_host_participant_unregister(&g_hp);atomic_store(&g_hp_quit,1);pthread_join(hp,NULL);}
    check(!s2a_android_guest_writers_begin(),"epoch before entry");struct job newborn={0};pthread_t child;check(!pthread_create(&child,NULL,worker,&newborn),"spawn during epoch");usleep(10000);check(!atomic_load(&newborn.phase),"new entry stopped");s2a_android_guest_writers_end();until(&newborn.phase,3);stop(&newborn,child);
    struct job exiting;pthread_t exiting_thread=start(&exiting,5);check(!pthread_create(&releaser,NULL,release_later,&exiting),"exit release helper");check(!s2a_android_guest_writers_begin(),"exit drains pinned roster");check(exiting.thread->exited&&exiting.thread->closed&&exiting.thread->pins==1,"exit metadata pinned until epoch end");s2a_android_guest_writers_end();pthread_join(releaser,NULL);check(!pthread_join(exiting_thread,NULL),"actual ExitThread joins");
    struct job locked;pthread_t lock=start(&locked,3);check(s2a_android_guest_writers_begin()==ETIMEDOUT,"native G holder cancels");atomic_store(&locked.release,1);until(&locked.phase,3);stop(&locked,lock);
    struct job inflight;pthread_t flight=start(&inflight,1);check(s2a_android_guest_writers_begin()==ETIMEDOUT,"inflight callback cancels");check(!atomic_load(&android_vm_epoch),"cancel clears epoch");before=atomic_load(&spinning.count);usleep(10000);check(atomic_load(&spinning.count)>before,"cancel resumes guest");atomic_store(&inflight.release,1);until(&inflight.phase,3);stop(&inflight,flight);
    check(!s2a_android_guest_writers_begin(),"later epoch succeeds");s2a_android_guest_writers_end();stop(&spinning,spin);check(!s2a_android_guest_writers_begin(),"zero guest admission");s2a_android_guest_writers_end();printf("PASS %d real thread-owner checks\n",checks);return 0;}

int main(int argc,char **argv) {
    alarm(30);
    int result=thread_modes(argc,argv);
    return pw_finish(argc>1?argv[1]:"noarg",result,checks);
}
