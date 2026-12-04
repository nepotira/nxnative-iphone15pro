#include "nvn_capture.h"
#include "nvn_hmap.h"

void *objc_autoreleasePoolPush(void);
void objc_autoreleasePoolPop(void *);

// Ready continuations of NVN queues share the renderer's one ordered Metal queue.
// An unresolved wait parks its queue, never the submitting CPU or another queue.
typedef struct nq_receipt { unsigned refs, published; uint64_t fence, present, copy; } nq_receipt;   // present, copy: a present's display ticket and its snapshot copy (mtl_present)
typedef struct nq_signal { volatile uint32_t *event; unsigned mode; uint32_t value; } nq_signal;
typedef struct nq_node {
    struct nq_node *next;
    uint8_t *bytes; size_t length, capacity;
    unsigned kind, mode, closed, waiting; volatile uint32_t *event; uint32_t value;
    uint64_t wait_fence, event_predecessor, wait_since; unsigned wait_kind, wait_said, wait_present; const sync_t *sync_source; nq_receipt *receipt;
    nq_signal *signals; unsigned signal_count;   // NQ_COMMANDS: every event signal it records, in order (nq_event_issued at its commit)
    tex_t texture; double period; int crop[4];
} nq_node;
typedef struct nq_owned { struct nq_owned *next; unsigned kind; uint64_t data[]; } nq_owned;
// An empty open job stays at the head of its queue until more nodes arrive.
typedef struct nq_job { struct nq_job *next; nq_node *first, *last; nq_receipt *receipt; nq_owned *owned; nvn_hmap objects; uint64_t frame, submitted;
    nq_node *staged_first, *staged_last; int open, waits; } nq_job;
// Recycled arenas for nq_job (with its nvn_hmap backing) and nq_node command buffers to eliminate per-submission calloc/realloc/free churn.
enum { NQ_BUF_POOL_MAX = 8, NQ_BUF_POOL_CAP_MAX = 2u << 20, NQ_JOB_POOL_MAX = 16 };
static pthread_mutex_t nq_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static struct { uint8_t *bytes; size_t cap; int advised; } nq_buf_pool[NQ_BUF_POOL_MAX];
static int nq_buf_pool_n;
static nq_job *nq_job_pool;
static int nq_job_pool_n;
// DM_MEM_MADVISE=0|1 (default 1 on iOS, 0 on macOS): hint page-aligned interiors of idle pooled command buffers (>= 64 KiB) with MADV_FREE_REUSABLE so iOS Jetsam deducts them from physical footprint without munmap churn.
static int nq_madvise_on(void) {
    static _Atomic int v = -1;
    int c = atomic_load_explicit(&v, memory_order_relaxed);
    if (c < 0) {
        const char *e = getenv("DM_MEM_MADVISE");
#if TARGET_OS_IPHONE
        c = !(e && !strcmp(e, "0"));
#else
        c = (e && !strcmp(e, "1")) ? 1 : 0;
#endif
        atomic_store_explicit(&v, c, memory_order_relaxed);
    }
    return c;
}
static int nq_buf_advise(uint8_t *bytes, size_t cap, int reusable) {
#if defined(__APPLE__) && defined(MADV_FREE_REUSABLE) && defined(MADV_FREE_REUSE)
    if (!bytes || cap < (64u << 10)) return 0;
    static uintptr_t ps;
    if (!ps) { long p = sysconf(_SC_PAGESIZE); ps = p > 0 ? (uintptr_t)p : 16384u; }
    uintptr_t lo = ((uintptr_t)bytes + ps - 1u) & ~(ps - 1u);
    uintptr_t hi = ((uintptr_t)bytes + cap) & ~(ps - 1u);
    if (hi <= lo) return 0;
    return madvise((void *)lo, hi - lo, reusable ? MADV_FREE_REUSABLE : MADV_FREE_REUSE) == 0;
#else
    (void)bytes; (void)cap; (void)reusable; return 0;
#endif
}
void nvn_queue_pool_trim(int drop_all) {
    struct { uint8_t *bytes; size_t cap; int advised; } drop_bufs[NQ_BUF_POOL_MAX]; int nbuf = 0;
    nq_job *drop_jobs = NULL;
    pthread_mutex_lock(&nq_pool_mu);
    int keep = drop_all ? 0 : 2;
    while (nq_buf_pool_n > keep) {
        nq_buf_pool_n--;
        drop_bufs[nbuf].bytes = nq_buf_pool[nq_buf_pool_n].bytes;
        drop_bufs[nbuf].cap = nq_buf_pool[nq_buf_pool_n].cap;
        drop_bufs[nbuf].advised = nq_buf_pool[nq_buf_pool_n].advised;
        nbuf++;
    }
    if (drop_all) {
        drop_jobs = nq_job_pool; nq_job_pool = NULL; nq_job_pool_n = 0;
    } else {
        while (nq_job_pool_n > 4 && nq_job_pool) {
            nq_job *j = nq_job_pool; nq_job_pool = j->next; nq_job_pool_n--;
            j->next = drop_jobs; drop_jobs = j;
        }
    }
    pthread_mutex_unlock(&nq_pool_mu);
    for (int i = 0; i < nbuf; i++) {
        if (drop_bufs[i].advised) nq_buf_advise(drop_bufs[i].bytes, drop_bufs[i].cap, 0);
        free(drop_bufs[i].bytes);
    }
    for (nq_job *j = drop_jobs, *nx; j; j = nx) { nx = j->next; free(j->objects.keys); free(j->objects.vals); free(j); }
}
static void nq_buf_take(uint8_t **bytes, size_t *cap) {
    int advised = 0;
    pthread_mutex_lock(&nq_pool_mu);
    if (nq_buf_pool_n > 0) {
        int best = 0;
        for (int i = 1; i < nq_buf_pool_n; i++) if (nq_buf_pool[i].cap > nq_buf_pool[best].cap) best = i;
        *bytes = nq_buf_pool[best].bytes; *cap = nq_buf_pool[best].cap; advised = nq_buf_pool[best].advised;
        nq_buf_pool[best] = nq_buf_pool[--nq_buf_pool_n];
        pthread_mutex_unlock(&nq_pool_mu);
        if (advised) nq_buf_advise(*bytes, *cap, 0);
        return;
    }
    pthread_mutex_unlock(&nq_pool_mu);
    *bytes = NULL; *cap = 0;
}
static void nq_buf_put(uint8_t *bytes, size_t cap) {
    if (!bytes) return;
    if (cap >= 4096 && cap <= NQ_BUF_POOL_CAP_MAX) {
        int advised = nq_madvise_on() ? nq_buf_advise(bytes, cap, 1) : 0;
        pthread_mutex_lock(&nq_pool_mu);
        if (nq_buf_pool_n < NQ_BUF_POOL_MAX) {
            nq_buf_pool[nq_buf_pool_n].bytes = bytes;
            nq_buf_pool[nq_buf_pool_n].cap = cap;
            nq_buf_pool[nq_buf_pool_n].advised = advised;
            nq_buf_pool_n++;
            pthread_mutex_unlock(&nq_pool_mu);
            return;
        }
        pthread_mutex_unlock(&nq_pool_mu);
        if (advised) nq_buf_advise(bytes, cap, 0);
    }
    free(bytes);
}
static nq_job *nq_job_alloc(void) {
    pthread_mutex_lock(&nq_pool_mu);
    nq_job *j = nq_job_pool;
    if (j) { nq_job_pool = j->next; nq_job_pool_n--; }
    pthread_mutex_unlock(&nq_pool_mu);
    if (j) {
        nvn_hmap saved = j->objects;
        memset(j, 0, sizeof *j);
        j->objects = saved;
        return j;
    }
    j = calloc(1, sizeof *j);
    if (!j) die("queue job allocation failed");
    return j;
}
static void nq_job_free(nq_job *j) {
    for(nq_owned *o=j->owned,*next;o;o=next) { next=o->next; if(o->kind==CAP_K_PROG) mtl_prog_unpin((prog_t *)o->data); else if(o->kind==CAP_K_TEX) mtl_tex_unpin(((tex_t *)o->data)->serial); free(o); }
    j->owned = NULL;
    if (j->objects.cap <= 2048) {
        nvn_hm_clear(&j->objects, NULL);
        pthread_mutex_lock(&nq_pool_mu);
        if (nq_job_pool_n < NQ_JOB_POOL_MAX) {
            j->next = nq_job_pool; nq_job_pool = j; nq_job_pool_n++;
            pthread_mutex_unlock(&nq_pool_mu);
            return;
        }
        pthread_mutex_unlock(&nq_pool_mu);
    }
    free(j->objects.keys); free(j->objects.vals); free(j);
}
static int nq_snapshot_address(void *ctx,uint64_t *field,uint64_t len,int writable) { (void)ctx;(void)field;(void)len;(void)writable;return 1; }
static int nq_snapshot_object(void *ctx,int kind,uint64_t *field,uint8_t *payload,uint32_t size) {
    (void)payload;(void)size; nq_job *j=ctx; if(!*field || (kind!=CAP_K_PROG && kind!=CAP_K_TEX)) return 1;
    uint64_t key[2]={*field,(unsigned)kind}; nq_owned *o=nvn_hm_get(&j->objects,key);
    if(!o) {
        size_t bytes=kind==CAP_K_PROG?sizeof(prog_t):sizeof(tex_t); o=calloc(1,sizeof *o+bytes); if(!o) die("queue descriptor allocation failed");
        o->kind=kind; o->next=j->owned; j->owned=o;
        if(kind==CAP_K_PROG) {
            prog_t *copy=(prog_t *)o->data;
            const prog_t *source=(const prog_t *)(uintptr_t)*field;
            if(j->open) mtl_prog_snapshot_pin(copy,source);
            else mtl_prog_snapshot(copy,source);
        } else { memcpy(o->data,(const void *)(uintptr_t)*field,bytes); mtl_tex_pin(((tex_t *)o->data)->serial); }
        nvn_hm_put(&j->objects,key,o);
    }
    *field=(uintptr_t)o->data;return 1;
}
static const cap_ops nq_snapshot_ops={nq_snapshot_address,nq_snapshot_object};
static void *nq_copy_cpu(nq_job *j,const void *src,uint64_t count,size_t stride) {
    if(!count)return NULL;
    if(!src || count>(SIZE_MAX-sizeof(nq_owned))/stride)die("invalid acceleration-structure descriptor array");
    size_t n=(size_t)count*stride;nq_owned *o=calloc(1,sizeof *o+n);if(!o)die("AS descriptor snapshot allocation failed");
    o->next=j->owned;j->owned=o;memcpy(o->data,src,n);return o->data;
}
static void nq_as_snapshot(nq_job *j,p_as_build *p) {
    nvn_as_build *builds=nq_copy_cpu(j,p->builds,p->count,sizeof *builds);p->builds=builds;
    for(uint64_t i=0;i<p->count;i++)builds[i].geometries=nq_copy_cpu(j,builds[i].geometries,builds[i].count,sizeof(nvn_as_geometry));
    p->post=nq_copy_cpu(j,p->post,p->post_count,sizeof(nvn_as_post));
}
typedef struct nq_queue {
    struct nq_queue *next; uint64_t serial, physical, present, copy, wait_passed; int origin;   // wait_passed: guest ns a wait it held for passed (mtl_sub_ready)
    nq_job *first, *last; nq_receipt *tail;
} nq_queue;
static pthread_mutex_t nq_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t nq_cv = PTHREAD_COND_INITIALIZER;
static pthread_once_t nq_once = PTHREAD_ONCE_INIT;
static nq_queue *nq_queues;
static int nq_test_held;   // nvn_queue_test_hold: replay takes no queued work while set (unit tests only)
// The last GPU write of each event word not yet landed: its submission's fence, and for a WRITE signal the value it leaves (exact). A wait the queued value satisfies needs no
// completion: its continuation is encoded after the writer's on the one ordered Metal queue, as the next submission of one NVN queue is, and memory the writer's completion lands
// on the CPU (reports, render-target readbacks) is that same in-flight case. An ADD's result depends on the writes landing before it, so such a wait still waits for them
typedef struct nq_event_write { struct nq_event_write *next; volatile uint32_t *word; uint64_t fence; uint32_t value; int exact; } nq_event_write;
static nq_event_write *nq_event_writes;
static uint64_t nq_event_pending(volatile uint32_t *word) { for(nq_event_write *w=nq_event_writes;w;w=w->next) if(w->word==word) return w->fence; return 0; }
static nq_event_write *nq_event_write_of(volatile uint32_t *word) { nq_event_write *w=nq_event_writes; while(w && w->word!=word) w=w->next; return w; }
static void nq_event_issued(volatile uint32_t *word,uint64_t fence,unsigned mode,uint32_t value) {
    nq_event_write *w=nq_event_write_of(word);
    if(!w) { w=calloc(1,sizeof *w); if(!w) die("event ordering allocation failed"); w->word=word; w->next=nq_event_writes; nq_event_writes=w; }
    w->fence=fence; w->value=value; w->exact=mode==0;
}

enum { NQ_COMMANDS, NQ_EVENT, NQ_SYNC, NQ_FENCE, NQ_PRESENT };
static nq_receipt *nq_new(void) { nq_receipt *r=calloc(1,sizeof *r); if(!r) die("queue receipt allocation failed"); r->refs=1; return r; }
static void nq_put(nq_receipt *r) { if(r && !--r->refs) free(r); }
static void nq_release_sync_locked(sync_t *s) {
    if (s->fenced == 3) nq_put((nq_receipt *)(uintptr_t)s->fence);
    else if (s->fenced == 4) { uint64_t tk = nvn_acq_unref_take_ticket(s->fence); if (tk) nq_put((nq_receipt *)(uintptr_t)tk); }
    s->fenced = 0; s->fence = 0;
}
static void nq_set_sync(sync_t *s,nq_receipt *r) { nq_release_sync_locked(s); r->refs++; s->fence=(uintptr_t)r; s->fenced=3; }
void nvn_sync_release(sync_t *s) { pthread_mutex_lock(&nq_mu); nq_release_sync_locked(s); pthread_mutex_unlock(&nq_mu); }
void nvn_sync_set_acq(sync_t *s, uint64_t handle) { pthread_mutex_lock(&nq_mu); nq_release_sync_locked(s); s->fence = handle; s->fenced = 4; pthread_mutex_unlock(&nq_mu); }
uint64_t nvn_sync_ref_acq(const sync_t *s) {
    pthread_mutex_lock(&nq_mu);
    uint64_t h = s->fenced == 4 ? s->fence : 0;
    if (h) nvn_acq_ref(h);
    pthread_mutex_unlock(&nq_mu);
    return h;
}
static nq_queue *nq_get(queue_t *q) {
    nq_queue *p=nq_queues; while(p && p->serial!=q->serial) p=p->next;
    if(!p) { p=calloc(1,sizeof *p); if(!p) die("queue state allocation failed"); p->serial=q->serial; p->origin=q->origin_ll; p->next=nq_queues; nq_queues=p; }
    return p;
}
static void nq_publish(nq_receipt *r,uint64_t fence) { r->fence=fence; r->published=1; pthread_cond_broadcast(&nq_cv); }
static int nq_predicate(uint32_t current,unsigned mode,uint32_t target) { return mode==0 ? current==target : (uint32_t)(current-target)<0x80000000u; }
static int nq_sync_encoded(const sync_t *s,uint64_t *fence) {
    if(s->fenced==3) { nq_receipt *r=(nq_receipt *)(uintptr_t)s->fence; if(!r->published) return 0; *fence=r->fence; return 1; }
    if(!s->fenced) return 0; *fence=s->fence; return 1;
}
void nvn_queue_gpu_progress(void) {
    pthread_mutex_lock(&nq_mu); uint64_t done=mtl_completed_fence(); nq_event_write **p=&nq_event_writes;
    while(*p) { nq_event_write *w=*p; if(w->fence<=done) { *p=w->next; free(w); } else p=&w->next; }
    pthread_cond_broadcast(&nq_cv); pthread_mutex_unlock(&nq_mu);
}
static void nq_event_publish(volatile uint32_t *word,unsigned mode,uint32_t value,uint64_t gpu_fence) {
    pthread_mutex_lock(&nq_mu);
    if(mode==1) atomic_fetch_add_explicit((_Atomic uint32_t *)word,value,memory_order_release);
    else atomic_store_explicit((_Atomic uint32_t *)word,value,memory_order_release);
    atomic_thread_fence(memory_order_seq_cst);
    // Latch waits already reached: a subsequent signal must not erase a release.
    for(nq_queue *q=nq_queues;q;q=q->next) if(q->first && q->first->first) {
        nq_node *n=q->first->first;
        if(n->kind==NQ_EVENT && n->waiting && n->event==word && (gpu_fence ? gpu_fence>=n->event_predecessor : nq_event_pending(word)<=mtl_completed_fence()) && nq_predicate(atomic_load_explicit((_Atomic uint32_t *)word,memory_order_acquire),n->mode,n->value)) { n->event=NULL; n->wait_fence=gpu_fence; }
    }
    pthread_cond_broadcast(&nq_cv); pthread_mutex_unlock(&nq_mu);
}
void nvn_event_publish(volatile uint32_t *word,unsigned mode,uint32_t value) { nq_event_publish(word,mode,value,0); }
void nvn_event_publish_gpu(volatile uint32_t *word,unsigned mode,uint32_t value,uint64_t fence) { nq_event_publish(word,mode,value,fence); }
static void nq_snapshot_sync(nq_node *n,const sync_t *s) {
    n->wait_kind=s->fenced; n->wait_fence=s->fence; n->wait_present=0;
    if(s->fenced==3) { n->receipt=(nq_receipt *)(uintptr_t)s->fence; n->receipt->refs++; }
    else if(s->fenced==4) {
        uint64_t gf=0, tk=0; nvn_acq_snapshot(s->fence,&gf,&tk);
        n->wait_fence=gf;
        if(tk) { n->receipt=(nq_receipt *)(uintptr_t)tk; n->receipt->refs++; n->wait_present=1; }
    }
}
typedef struct { uint64_t wall, cpu, instr, cycles, sys; int detailed; } nq_cost;
static int nq_xlate_stats_on(void) {
    static _Atomic int v = -1;
    int cur = atomic_load_explicit(&v, memory_order_relaxed);
    if (cur < 0) {
        const char *e = getenv("DM_NVN_XLATE_STATS");
        cur = e && atoi(e) != 0;
        atomic_store_explicit(&v, cur, memory_order_relaxed);
    }
    return cur;
}
static nq_cost nq_cost_begin(void) {
    nq_cost c={.wall=now_ns(),.detailed=nq_xlate_stats_on()};
    if(c.detailed) { c.cpu=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); c.sys=thr_sys_ns(); thr_counts(&c.instr,&c.cycles); }
    return c;
}
static void nq_cost_end(nq_cost c, int frame_changed) {
    uint64_t dw=now_ns()-c.wall;
    atomic_fetch_add(&g_nvn_ns,dw); atomic_fetch_add(&g_sub_wall_ns,dw); atomic_fetch_add(&g_cum_sub_wall_ns,dw);
    if(c.detailed) {
        uint64_t dc=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)-c.cpu, ins=0, cyc=0; thr_counts(&ins,&cyc);
        atomic_fetch_add(&g_sub_cpu_ns,dc); atomic_fetch_add(&g_cum_sub_cpu_ns,dc);
        atomic_fetch_add(&g_sub_instr,ins-c.instr); atomic_fetch_add(&g_cum_sub_instr,ins-c.instr);
        atomic_fetch_add(&g_cum_sub_cyc,cyc-c.cycles); atomic_fetch_add(&g_cum_sub_sys_ns,thr_sys_ns()-c.sys);
    } else if(frame_changed) {
        // Sample thread CPU, kernel time, instructions, and cycles once per frame boundary instead of 6 Mach traps per NVN job.
        static uint64_t prev_cpu, prev_ins, prev_cyc, prev_sys;
        uint64_t cur_cpu=clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID), cur_sys=thr_sys_ns(), cur_ins=0, cur_cyc=0; thr_counts(&cur_ins,&cur_cyc);
        if(prev_cpu) {
            uint64_t dc=cur_cpu>=prev_cpu?cur_cpu-prev_cpu:0;
            uint64_t di=cur_ins>=prev_ins?cur_ins-prev_ins:0;
            uint64_t dy=cur_cyc>=prev_cyc?cur_cyc-prev_cyc:0;
            uint64_t ds=cur_sys>=prev_sys?cur_sys-prev_sys:0;
            atomic_fetch_add(&g_sub_cpu_ns,dc); atomic_fetch_add(&g_cum_sub_cpu_ns,dc);
            atomic_fetch_add(&g_sub_instr,di); atomic_fetch_add(&g_cum_sub_instr,di);
            atomic_fetch_add(&g_cum_sub_cyc,dy); atomic_fetch_add(&g_cum_sub_sys_ns,ds);
        }
        prev_cpu=cur_cpu; prev_ins=cur_ins; prev_cyc=cur_cyc; prev_sys=cur_sys;
    }
}
static void *nq_worker(void *unused) {
    (void)unused; pthread_setname_np("NVN queue replay");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE,0);
    void *rt=nvn_rt_join("queue replay thread");   // it carries the frame's submissions: it declares the frame's deadline too (hle_nvn.c rt_tick)
    uint64_t frame=UINT64_MAX;
    for(;;) {
        pthread_mutex_lock(&nq_mu); nq_queue *q=NULL; nq_node *n=NULL; nq_job *j=NULL;
        for(;;) {
        scan_again:;
            if(nq_test_held) { pthread_cond_wait(&nq_cv,&nq_mu); continue; }
            int mapped_event_wait=0;
            for(q=nq_queues;q;q=q->next) {
                j=q->first; if(!j) continue; n=j->first;
                if(!n && j->open) continue;   // a streamed submission still being copied: its next node is not published yet
                if(!n) { nq_publish(j->receipt,q->physical); q->first=j->next; if(!q->first) q->last=NULL; nq_put(j->receipt);
                    pthread_mutex_unlock(&nq_mu); pthread_mutex_lock(&g_sub_mu); void *pool=objc_autoreleasePoolPush(); nq_job_free(j); objc_autoreleasePoolPop(pool); pthread_mutex_unlock(&g_sub_mu); pthread_mutex_lock(&nq_mu); goto scan_again; }
                if(n->kind==NQ_EVENT && n->event) {
                    uint64_t predecessor=nq_event_pending(n->event);
                    if(!n->waiting) n->event_predecessor=predecessor;
                    // The queued GPU write satisfies the wait: the GPU runs this continuation after it (nq_event_write). Ocarina of Time waits on about 25 events a frame; each wait
                    // for the writer's completion left the GPU idle while the host encoded the next submission, 2 ms of its 14.5 ms frame, which its dynamic resolution read as work
                    nq_event_write *queued=predecessor>mtl_completed_fence() ? nq_event_write_of(n->event) : NULL;
                    // The writer's fence goes with the wait (q->physical below): a fence right behind it waits for the writer
                    if(queued && queued->exact && nq_predicate(queued->value,n->mode,n->value)) { n->wait_fence=queued->fence; break; }
                    if(predecessor>mtl_completed_fence() || !nq_predicate(atomic_load_explicit((_Atomic uint32_t *)n->event,memory_order_acquire),n->mode,n->value)) {
                        // A queue held more than 5 s by one event wait: what it waits for, since the game's own GPU watchdog acts on the fences behind it (PRAGMATA aborts after 15 s)
                        uint64_t t=now_ns(); if(!n->wait_since) n->wait_since=t;
                        else if(t-n->wait_since>5000000000ull && !n->wait_said) { static _Atomic int said; n->wait_said=1; if(atomic_fetch_add(&said,1)<8)
                            LOG("[RED] queue %llu: an event wait has held it %.1f s: word %p is %#x, waiting for %s %#x; a GPU write of it is %s",(unsigned long long)q->serial,(t-n->wait_since)/1e9,(void *)n->event,
                                atomic_load_explicit((_Atomic uint32_t *)n->event,memory_order_acquire),n->mode==0?"equal to":"at least",n->value,predecessor>mtl_completed_fence()?"queued, not completed":"not queued"); }
                        n->waiting=1; mapped_event_wait=1; continue; }
                }
                if(n->kind==NQ_SYNC) {
                    if(n->receipt && !n->receipt->published) {
                        uint64_t t=now_ns(); if(!n->wait_since) n->wait_since=t;
                        else if(t-n->wait_since>5000000000ull && !n->wait_said) { static _Atomic int said; n->wait_said=1; if(atomic_fetch_add(&said,1)<8)
                            LOG("[RED] queue %llu: a sync wait has held it %.1f s: the fence it waits for (receipt %p) is not published yet",(unsigned long long)q->serial,(t-n->wait_since)/1e9,(void *)n->receipt); }
                        continue; }
                    // Targets are immutable snapshots. One Metal queue orders an encoded producer before this continuation. A sync not yet fenced when the wait was submitted
                    // (wait_kind 0) is a snapshot of nothing to wait for, and the wait passes. Sparking! ZERO, on one NVN queue, waits on a sync before that queue's own first
                    // fence of it at its first load, which runs on the console; parked here, the fence behind the wait never published and its SyncWait stalled the game (#1808)
                }
                break;
            }
            if(q) break;
            // NVN events can also be changed by plain stores through mapped pool memory.
            // A bounded notification poll only while such a word is awaited complements API/callback wakes.
            if(mapped_event_wait) { struct timespec tick={0,1000000}; pthread_cond_timedwait_relative_np(&nq_cv,&nq_mu,&tick); }
            else pthread_cond_wait(&nq_cv,&nq_mu);
        }
        j->first=n->next; if(!j->first) j->last=NULL;
        // Round-robin ready queues: a continually fed independent producer cannot starve another queue.
        if(q->next) { nq_queue **link=&nq_queues; while(*link!=q) link=&(*link)->next; *link=q->next; nq_queue *tail=nq_queues; while(tail->next) tail=tail->next; tail->next=q; q->next=NULL; }
        uint64_t wait_phys=0, wait_copy=0;
        if(n->kind==NQ_SYNC || n->kind==NQ_EVENT) {
            if(n->kind==NQ_SYNC && n->wait_present && n->receipt) { wait_phys=n->receipt->present; wait_copy=n->receipt->copy; }
            uint64_t f=n->wait_present ? n->wait_fence : (n->receipt ? n->receipt->fence : n->wait_fence);
            if(f>q->physical) q->physical=f;
        }
        if((n->kind==NQ_SYNC || n->kind==NQ_EVENT) && n->wait_since) q->wait_passed=guest_ns();   // the GPU could not start what follows before this either
        if(n->kind==NQ_FENCE) nq_publish(n->receipt,q->physical);
        pthread_mutex_unlock(&nq_mu);
        if(wait_phys || wait_copy) mtl_present_wait_texture(wait_phys,wait_copy);
        uint64_t fence=0, present=0, copy=0;
        if(n->kind==NQ_COMMANDS || n->kind==NQ_PRESENT) {
            nvn_rt_tick(rt);
            dm_host_mutex_lock(&g_sub_mu); void *pool=objc_autoreleasePoolPush();
            dm_host_work++; mtl_prepare(); dm_host_work--;
            gfx_enter(); nq_cost cost=nq_cost_begin();
            int frame_changed=(frame!=j->frame);
            if(frame_changed) { frame=j->frame; mtl_set_frame(frame); }
            mtl_queue_activate(q->serial); mtl_set_queue_origin_lower_left(q->origin);
            if(n->kind==NQ_COMMANDS) {
                uint64_t handle=(uintptr_t)n->bytes;
                nvn_cap_submit(1,&handle);
                mtl_sub_begin(); mtl_sub_ready(j->submitted>q->wait_passed?j->submitted:q->wait_passed); nvn_ft_poll();
                mtl_exec_rest(NULL,0); mtl_exec(n->bytes); fence=mtl_sub_commit();
            } else {
                nvn_cap_present(&n->texture,n->crop);
                present=mtl_present(&n->texture,n->period,n->crop,&copy); mtl_tex_unpin(n->texture.serial);
            }
            nq_cost_end(cost, frame_changed); gfx_leave(); objc_autoreleasePoolPop(pool); pthread_mutex_unlock(&g_sub_mu);
        }
        pthread_mutex_lock(&nq_mu); if(n->kind==NQ_PRESENT) { q->present=present; q->copy=copy; j->receipt->present=present; j->receipt->copy=copy; } if(fence) { q->physical=fence; for(unsigned i=0;i<n->signal_count;i++) nq_event_issued(n->signals[i].event,fence,n->signals[i].mode,n->signals[i].value); } if(n->receipt) nq_put(n->receipt); uint8_t *old_bytes=n->bytes; size_t old_cap=n->capacity; free(n->signals); free(n); pthread_cond_broadcast(&nq_cv); pthread_mutex_unlock(&nq_mu);
        nq_buf_put(old_bytes, old_cap);
    }
    return NULL;
}
static void nq_start(void) { pthread_t t; if(pthread_create(&t,NULL,nq_worker,NULL)) die("NVN queue worker failed"); pthread_detach(t); }
// Only the producer touches the staged list. The worker takes nodes from first / last.
static nq_node *nq_append(nq_job *j,unsigned kind) {
    nq_node *n=calloc(1,sizeof *n); if(!n) die("queue continuation allocation failed");
    n->kind=kind;
    if(kind==NQ_COMMANDS) nq_buf_take(&n->bytes,&n->capacity);
    if(j->staged_last) j->staged_last->next=n; else j->staged_first=n;
    j->staged_last=n;
    j->waits|=kind==NQ_EVENT || kind==NQ_SYNC;
    return n;
}
// Under nq_mu at a wait/fence boundary or at end of input: snapshot the syncs in
// command order before the worker can take any of these completed nodes.
static void nq_publish_staged(nq_job *j) {
    if(!j->staged_first) return;
    for(nq_node *n=j->staged_first;n;n=n->next) {
        if(!n->sync_source) continue;
        if(n->kind==NQ_FENCE) nq_set_sync((sync_t *)n->sync_source,n->receipt);
        else nq_snapshot_sync(n,n->sync_source);
        n->sync_source=NULL;
    }
    if(j->last) j->last->next=j->staged_first; else j->first=j->staged_first;
    j->last=j->staged_last;
    j->staged_first=j->staged_last=NULL;
}
static void nq_reserve(nq_node *n, size_t extra) {
    if (extra > SIZE_MAX - n->length) die("queue commands allocation overflow");
    size_t want = n->length + extra;
    if (want > n->capacity) {
        size_t cap = n->capacity <= SIZE_MAX / 2 ? 2 * n->capacity : want;
        cap = cap < want ? want : cap;
        if (cap < 4096) cap = 4096;
        void *grown = realloc(n->bytes, cap);
        if (!grown) die("queue commands allocation failed");
        n->bytes = grown;
        n->capacity = cap;
    }
}
// Grow geometrically so flattening a large submission does not reallocate its command records at every page.
static inline void nq_bytes(nq_node *n, const void *bytes, size_t length) {
    if (!length) return;
    if (__builtin_expect(length > n->capacity - n->length, 0)) nq_reserve(n, length);
    memcpy(n->bytes + n->length, bytes, length);
    n->length += length;
}
// Known commands that carry zero CAP_K_PROG / CAP_K_TEX object pointers (nq_snapshot_address is a no-op): skip cap_rec_fields() indirect dispatch on the hot flatten path.
static inline int nq_op_no_obj(uint32_t op) {
    switch (op) {
        case OP_BEGIN: case OP_CLEAR_COLOR: case OP_CLEAR_DS: case OP_VIEWPORTS: case OP_SCISSOR: case OP_DEPTH_RANGE:
        case OP_BIND_STATE: case OP_BIND_VATTR: case OP_BIND_VSTREAM: case OP_BIND_VBUF: case OP_BIND_VBUF1:
        case OP_BIND_UBO: case OP_BIND_UBO_SMALL: case OP_BIND_SSBO: case OP_BIND_TEX: case OP_BIND_TEX1:
        case OP_BIND_SAMP: case OP_BIND_IMG: case OP_STENCIL: case OP_POLY_OFFSET: case OP_BARRIER: case OP_COPY_STRIDE:
        case OP_BLEND_COLOR: case OP_RESET_COUNTER: case OP_REPORT_COUNTER: case OP_DEPTH_CLAMP: case OP_PATCH_SIZE:
        case OP_LINE_WIDTH: case OP_RAST_DISCARD: case OP_VP_SWIZZLE: case OP_PRIM_RESTART: case OP_ALPHA_REF:
        case OP_PUSH_CONST: case OP_DRAW: case OP_DRAW_IDX: case OP_MULTI_DRAW: case OP_DRAW_TEX: case OP_DISPATCH:
        case OP_COPY_B2B: case OP_UPDATE_UB: case OP_CLEAR_BUF: case OP_TF_BIND: case OP_TF_STATE: case OP_RENDER_COND:
        case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: case OP_SIGNAL_EVENT:
            return 1;
        default:
            return 0;
    }
}
static void nq_signal_add(nq_node *n,nq_signal s) {
    if(!(n->signal_count&(n->signal_count-1))) { n->signals=realloc(n->signals,(n->signal_count?2*n->signal_count:1)*sizeof *n->signals); if(!n->signals) die("queue signals allocation failed"); } // NOLINT(bugprone-suspicious-realloc-usage): allocation failure aborts
    n->signals[n->signal_count++]=s;
}
static void nq_end(nq_job *j) { if(j->staged_last && j->staged_last->kind==NQ_COMMANDS && !j->staged_last->closed) { op_hdr end={OP_END,8}; nq_bytes(j->staged_last,&end,8); j->staged_last->closed=1; } }
// One record of a recording, copied into the job (its object pointers snapshotted); waits and fences cut the job. A signal does not: its value is published when the commands
// it is among complete (mtl_sub_event), and a wait on it is ordered by that value or, while it is in flight, by the fence of those commands (nq_event_write), so the node keeps
// every signal it records. Each node is a Metal command buffer of its own, so a cut ends the open render pass: BioShock Infinite signals an event per occlusion query, and a cut
// at each took its title screen from 88 to 189 passes a frame and from 734 MB to 2.58 GB of attachment loads (issue #2112)
static void nq_record_one(nq_job *j,const uint8_t *p,op_hdr h) {
    const uint8_t *a=p+8;
    if(h.op==OP_END || h.op==OP_JUMP || h.op==OP_CALL) die("NVN command list: a %s record inside a recording's piece at %p",h.op==OP_END?"END":h.op==OP_JUMP?"JUMP":"CALL",(const void *)p);
    if(h.op==OP_WAIT_EVENT || h.op==OP_WAIT_SYNC || h.op==OP_FENCE_SYNC) {
        nq_end(j); nq_node *n=nq_append(j,h.op==OP_WAIT_EVENT?NQ_EVENT:h.op==OP_WAIT_SYNC?NQ_SYNC:NQ_FENCE);
        if(h.op==OP_WAIT_EVENT) { memcpy(&n->event,a,8); memcpy(&n->mode,a+8,4); memcpy(&n->value,a+12,4); }
        else { memcpy(&n->sync_source,a,8); if(h.op==OP_FENCE_SYNC) n->receipt=nq_new(); }
        if(j->open) {
            pthread_mutex_lock(&nq_mu);
            nq_publish_staged(j);
            pthread_cond_broadcast(&nq_cv);
            pthread_mutex_unlock(&nq_mu);
        }
    } else {
        nq_node *n=j->staged_last; if(!n || n->kind!=NQ_COMMANDS || n->closed) n=nq_append(j,NQ_COMMANDS);
        size_t offset=n->length; nq_bytes(n,p,h.size); if(!n->bytes) die("queue commands: a record of %u bytes",h.size);
        if(!nq_op_no_obj(h.op)) {
            if(h.op==OP_AS_BUILD) {
                if(h.size<8+sizeof(p_as_build))die("invalid acceleration-structure command size");
                nq_as_snapshot(j,(p_as_build *)(n->bytes+offset+8));
            }
            if(!cap_rec_fields(h.op,n->bytes+offset+8,h.size,&nq_snapshot_ops,j)) die("queue snapshot: unknown command %u",h.op);
        }
        if(h.op==OP_SIGNAL_EVENT) {
            nq_signal sig; memcpy(&sig.event,a,8); memcpy(&sig.mode,a+8,4); memcpy(&sig.value,a+12,4); nq_signal_add(n,sig);
        }
    }
}
// A compact record (nvn_obj.h OPC_*) goes into the job as the canonical records it stands for
static void nq_record(nq_job *j,const uint8_t *p,op_hdr h) {
    if(!rec_compact(h.op)) { nq_record_one(j,p,h); return; }
    uint8_t x[REC_EXPAND_MAX] __attribute__((aligned(8))); size_t n=rec_expand(p,x);
    for(size_t o=0;o<n;) { op_hdr c; memcpy(&c,x+o,8); nq_record_one(j,x+o,c); o+=c.size; }
}
// A handle is the recording's control list (nvn_obj.h ctl_e): its pieces of records, its links to more control memory. Calls were copied in when they were recorded.
// A piece runs what its command memory holds at submit, as the GPU runs a command set's bytes: the records that fit in it (nvn_piece_record). A game may record over a called
// recording before the list that calls it is submitted (docs/reference/nvn-objects.md, "A called recording recorded over before its caller is submitted")
static void nq_flatten(nq_job *j,const uint8_t *list) {
    for(const uint8_t *e=list;;e+=8) {
        uint64_t v; memcpy(&v,e,8); unsigned k=ctl_kind(v);
        if(k==CTL_LINK) { e=ctl_addr(v)-8; continue; }
        if(k!=CTL_CHUNK) die("NVN command list %p: corrupt control entry %#llx at %p",(const void *)list,(unsigned long long)v,(const void *)e);
        const uint8_t *p=ctl_addr(v); size_t cbytes=ctl_chunk_bytes(v); const uint8_t *pe=p+cbytes; op_hdr h;
        if(cbytes && j->staged_last && j->staged_last->kind==NQ_COMMANDS && !j->staged_last->closed) nq_reserve(j->staged_last, cbytes+8);
        while(nvn_piece_record(list,v,p,pe,&h)) { nq_record(j,p,h); p+=h.size; }
        if(v&CTL_LAST) return;
    }
}
static void nq_enqueue(nq_queue *q,nq_job *j) { if(q->last) q->last->next=j; else q->first=j; q->last=j; nq_put(q->tail); q->tail=j->receipt; q->tail->refs++; pthread_cond_broadcast(&nq_cv); }
// Publish the job before copying so the worker can replay closed nodes while
// the game thread still owns the recording and copies its remaining commands.
void nvn_queue_submit(queue_t *q,int count,const uint64_t *handles) {
    pthread_once(&nq_once,nq_start); nq_job *j=nq_job_alloc(); j->receipt=nq_new();
    j->objects.klen=16; j->frame=dm_nvn_frame_count(); j->submitted=guest_ns();
    // No scheduler lock while copying descriptors or resolving shader libraries.
    dm_host_mutex_lock(&g_sub_mu); void *pool=objc_autoreleasePoolPush(); dm_host_work++; mtl_prepare(); dm_host_work--; nq_cost cost=nq_cost_begin();
    int stream=mtl_sub_stream_on();
    if(stream) {
        j->open=1;
        pthread_mutex_lock(&nq_mu); nq_enqueue(nq_get(q),j); pthread_mutex_unlock(&nq_mu);
        pthread_mutex_unlock(&g_sub_mu);
    }
    for(int i=0;i<count;i++) nq_flatten(j,(const uint8_t *)(uintptr_t)handles[i]); nq_end(j);
    nq_cost_end(cost, 0); objc_autoreleasePoolPop(pool);
    nvn_cap_queue(q->serial,j->waits);
    pthread_mutex_lock(&nq_mu); nq_publish_staged(j);
    if(stream) { j->open=0; pthread_cond_broadcast(&nq_cv); }
    else nq_enqueue(nq_get(q),j);
    pthread_mutex_unlock(&nq_mu);
    if(!stream) pthread_mutex_unlock(&g_sub_mu);
}
// The window retains this logical receipt until it reacquires or finalizes that image.
// Only replay turns it into a physical display ticket; present never waits on the guest thread.
uint64_t nvn_queue_present(queue_t *q,const tex_t *t,double period,const int crop[4]) {
    nvn_cap_queue(q->serial,0);
    pthread_once(&nq_once,nq_start); nq_job *j=nq_job_alloc();
    j->receipt=nq_new(); j->frame=dm_nvn_frame_count(); { void mtl_present_recorded(uint64_t); mtl_present_recorded(j->frame); }   // the game's own present count, for the screen wait (nvn_mtl.m)
    nq_node *n=nq_append(j,NQ_PRESENT);
    n->texture=*t; mtl_tex_pin(t->serial); n->period=period; if(crop) memcpy(n->crop,crop,sizeof n->crop);
    pthread_mutex_lock(&nq_mu); nq_publish_staged(j); j->receipt->refs++; uint64_t ticket=(uintptr_t)j->receipt;
    nq_enqueue(nq_get(q),j); pthread_mutex_unlock(&nq_mu); return ticket;
}
void nvn_queue_test_hold(int on) { pthread_mutex_lock(&nq_mu); nq_test_held=on; pthread_cond_broadcast(&nq_cv); pthread_mutex_unlock(&nq_mu); }
void nvn_queue_present_release(uint64_t ticket) {
    if(!ticket) return; pthread_mutex_lock(&nq_mu); nq_put((nq_receipt *)(uintptr_t)ticket); pthread_mutex_unlock(&nq_mu);
}
void nvn_queue_present_wait(uint64_t ticket) {
    if(!ticket) return; nq_receipt *r=(nq_receipt *)(uintptr_t)ticket;
    pthread_mutex_lock(&nq_mu); while(!r->published) pthread_cond_wait(&nq_cv,&nq_mu); uint64_t physical=r->present, copy=r->copy; pthread_mutex_unlock(&nq_mu);
    if(physical || copy) mtl_present_wait_texture(physical,copy);   // a snapshot can outlive its dropped display ticket
}
int nvn_queue_present_ready(uint64_t ticket) {
    if(!ticket) return 1; nq_receipt *r=(nq_receipt *)(uintptr_t)ticket;
    pthread_mutex_lock(&nq_mu); int pub=r->published; uint64_t physical=r->present, copy=r->copy; pthread_mutex_unlock(&nq_mu);
    return pub && mtl_present_texture_ready(physical,copy);
}
int nvn_queue_present_wait_timeout(uint64_t ticket, uint64_t timeout_ns) {
    if(!ticket) return 1;
    if(timeout_ns==UINT64_MAX) { nvn_queue_present_wait(ticket); return 1; }
    if(!timeout_ns) return nvn_queue_present_ready(ticket);
    uint64_t start=now_ns(); nq_receipt *r=(nq_receipt *)(uintptr_t)ticket;
    pthread_mutex_lock(&nq_mu);
    while(!r->published) {
        uint64_t el=now_ns()-start; if(el>=timeout_ns) { pthread_mutex_unlock(&nq_mu); return 0; }
        uint64_t left=timeout_ns-el; struct timespec ts={(time_t)(left/1000000000ull),(long)(left%1000000000ull)};
        pthread_cond_timedwait_relative_np(&nq_cv,&nq_mu,&ts);
    }
    uint64_t physical=r->present, copy=r->copy; pthread_mutex_unlock(&nq_mu);
    if(!physical && !copy) return 1;
    for(;;) {
        if(mtl_present_texture_ready(physical,copy)) return 1;
        uint64_t el=now_ns()-start; if(el>=timeout_ns) return 0;
        uint64_t left=timeout_ns-el, sl=left<1000000ull?left:1000000ull;
        sleep_until_ns(now_ns()+sl);
    }
}
void nvn_queue_fence(queue_t *q,sync_t *s) {
    pthread_mutex_lock(&nq_mu); nq_queue *p=nq_get(q);
    if(p->tail) nq_set_sync(s,p->tail); else { nq_release_sync_locked(s); s->fenced=1; s->fence=p->physical; }
    pthread_mutex_unlock(&nq_mu);
}
int nvn_sync_wait(const sync_t *s,uint64_t timeout) {
    uint64_t start=now_ns(),fence=0; pthread_mutex_lock(&nq_mu);
    while(!nq_sync_encoded(s,&fence)) {
        uint64_t elapsed=now_ns()-start; if(timeout!=UINT64_MAX && elapsed>=timeout) { pthread_mutex_unlock(&nq_mu); return 0; }
        if(timeout==UINT64_MAX) pthread_cond_wait(&nq_cv,&nq_mu);
        else { uint64_t left=timeout-elapsed; struct timespec ts={(time_t)(left/1000000000ull),(long)(left%1000000000ull)}; pthread_cond_timedwait_relative_np(&nq_cv,&nq_mu,&ts); }
    }
    pthread_mutex_unlock(&nq_mu); uint64_t elapsed=now_ns()-start;
    return mtl_wait(fence,timeout==UINT64_MAX?timeout:elapsed>=timeout?0:timeout-elapsed);
}
void nvn_queue_wait_sync(queue_t *q,const sync_t *s) {
    nvn_cap_queue(q->serial,1);
    pthread_once(&nq_once,nq_start); nq_job *j=nq_job_alloc(); j->receipt=nq_new();
    pthread_mutex_lock(&nq_mu); nq_snapshot_sync(nq_append(j,NQ_SYNC),s); nq_publish_staged(j); nq_enqueue(nq_get(q),j); pthread_mutex_unlock(&nq_mu);
}
void nvn_queue_finish(queue_t *q) { sync_t s={0}; nvn_queue_fence(q,&s); nvn_sync_wait(&s,UINT64_MAX); nvn_sync_release(&s);
    pthread_mutex_lock(&nq_mu); nq_queue *p=nq_get(q); uint64_t present=p->present, copy=p->copy; pthread_mutex_unlock(&nq_mu);
    if(present || copy) mtl_present_wait_texture(present,copy);   // a snapshot present: its copy has run, not the screen (the display link would pace a game that finishes every frame)
}
void nvn_queue_forget(queue_t *q) { nvn_queue_finish(q); pthread_mutex_lock(&nq_mu); nq_queue **p=&nq_queues; while(*p && (*p)->serial!=q->serial) p=&(*p)->next; if(*p) { nq_queue *old=*p; *p=old->next; nq_put(old->tail); free(old); } pthread_mutex_unlock(&nq_mu); }
