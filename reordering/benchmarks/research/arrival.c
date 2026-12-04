/* Controlled open-loop arrivals for Eventdev. No network traffic or machine writes.
 * Latency histograms: 256 subdivisions per power-of-two cycle range (<0.4% bins).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <stdatomic.h>
#include <time.h>
#include <unistd.h>
#include <rte_eal.h>
#include <rte_lcore.h>
#include <rte_launch.h>
#include <rte_cycles.h>
#include <rte_eventdev.h>
#include <rte_mempool.h>
#include <rte_service.h>
#include <rte_pause.h>
#include <rte_version.h>
#define NW 16
#define HB (64*256)
#define POOL 16384
#define MAGIC UINT64_C(0xbadbeef012345678)
struct item { uint64_t due, first, stage, magic; };
struct hist { uint64_t bins[HB], count, max; long double sum; };
struct worker {
    unsigned cpu, port;
    uint64_t completed, window_completed, stages[2], retries, empty, invalid, backwards;
    struct hist end_to_end, admitted, forward;
    uint64_t depth[4];
} __attribute__((aligned(64)));
static struct worker w[NW];
static struct rte_mempool *pool;
static unsigned workers=4, producer=1, service=4, burst=1, flows=64, sequences=64, priority=0;
static unsigned worker_cpus[NW]={2,3,5,6};
static uint8_t sched=RTE_SCHED_TYPE_PARALLEL;
static double seconds=30;
static uint64_t rate=100000, hz, end;
static atomic_uint_fast64_t start;
static atomic_int ready, stop, produced;
static struct published_slot { atomic_uint_fast64_t v; char pad[56]; } published[NW] __attribute__((aligned(64)));
static uint64_t offered, accepted, drops, producer_retries, alloc_fail, remaining;
static uint64_t producer_late_max;
static atomic_int clock_request, clock_reply;
static uint64_t remote_clock;

static uint64_t ns_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC_RAW,&t); return (uint64_t)t.tv_sec*1000000000+t.tv_nsec; }
static void add(struct hist *h,uint64_t x) {
    unsigned exp=x?63-__builtin_clzll(x):0;
    unsigned shift=exp>8?exp-8:0;
    unsigned idx=shift*256+(unsigned)(x>>shift);
    if(idx>=HB)idx=HB-1;
    h->bins[idx]++;h->count++;h->sum+=x;if(x>h->max)h->max=x;
}
/* Mapping above: x < 512 uses bin=x; higher ranges shift and add shift*256.
 * bin indices 256..511 are unshifted x; for i>=512: shift=i/256-1.
 */
static uint64_t hist_upper(unsigned i) { if(i<512)return i; unsigned sh=i/256-1; return ((uint64_t)(256+i%256+1)<<sh)-1; }
static double quantile(struct hist *h,double q) {
    uint64_t target=(uint64_t)(q*h->count+.999999), sum=0;
    for(unsigned i=0;i<HB;i++){sum+=h->bins[i];if(sum>=target)return hist_upper(i)*1e6/hz;}
    return 0;
}
static void merge(struct hist *a,struct hist *b) { a->count+=b->count;a->sum+=b->sum;if(b->max>a->max)a->max=b->max;for(unsigned i=0;i<HB;i++)a->bins[i]+=b->bins[i]; }
static void print_hist(const char *name,struct hist *h) {
    printf("\"%s\":{\"count\":%"PRIu64",\"mean_us\":%.9Lf,\"p50_us\":%.9f,\"p95_us\":%.9f,\"p99_us\":%.9f,\"max_us\":%.9f}",
           name,h->count,h->count?h->sum/h->count*1e6/hz:0,quantile(h,.50),quantile(h,.95),quantile(h,.99),h->max*1e6/hz);
}
static int worker_fn(void *arg) {
    struct worker *a=arg;struct rte_event ev[32];
    atomic_fetch_add(&ready,1);
    while(!start)rte_pause();
    while(!atomic_load_explicit(&stop,memory_order_relaxed)){
        uint16_t n=rte_event_dequeue_burst(0,a->port,ev,burst,0);
        if(!n){a->empty++;rte_pause();continue;}
        for(unsigned i=0;i<n;i++){
            struct item *it=ev[i].event_ptr;uint64_t now=rte_get_timer_cycles();
            if(it->magic!=MAGIC || it->first==0 || it->due==0){a->invalid++;atomic_store(&stop,1);break;}
            if(ev[i].queue_id==0){
                a->stages[0]++;it->stage=now;ev[i].queue_id=1;ev[i].op=RTE_EVENT_OP_FORWARD;
                ev[i].sched_type=sched;
            }else{
                if(!it->stage){a->invalid++;atomic_store(&stop,1);break;}
                a->stages[1]++;a->completed++;
                if(now<end)a->window_completed++;
                if(now<it->due || now<it->first || now<it->stage){a->backwards++;}
                else {add(&a->end_to_end,now-it->due);add(&a->admitted,now-it->first);add(&a->forward,now-it->stage);}
                if(ev[i].impl_opaque<4)a->depth[ev[i].impl_opaque]++;
                ev[i].op=RTE_EVENT_OP_RELEASE;
                /* Publish object back only after its RELEASE has been submitted below. */
            }
        }
        unsigned sent=0;
        while(sent<n && !atomic_load(&stop)){
            unsigned k=rte_event_enqueue_burst(0,a->port,ev+sent,n-sent);
            if(k<n-sent)a->retries++;
            /* After enqueue, forwarded payloads may already have moved. Never touch them. */
            for(unsigned j=sent;j<sent+k;j++)if(ev[j].op==RTE_EVENT_OP_RELEASE)rte_mempool_put(pool,ev[j].event_ptr);
            sent+=k;
        }
        atomic_store_explicit(&published[a-w].v,a->completed,memory_order_relaxed);
    }
    return 0;
}
static int producer_fn(void *unused) {
    (void)unused;struct rte_event pending[32];unsigned n=0;
    atomic_fetch_add(&ready,1);while(!start)rte_pause();
    uint64_t total=rate?(uint64_t)(rate*seconds):UINT64_MAX;
    while(!atomic_load(&stop)){
        uint64_t now=rte_get_timer_cycles();
        if(now>=end)break;
        /* Bound catch-up work each iteration. Scheduled times never move forward on retry. */
        for(unsigned k=0;k<burst && offered<total;k++){
            uint64_t due=rate?start+(uint64_t)(((__uint128_t)offered*hz)/rate):now;
            if(due>now)break;
            if(n==burst)break;
            struct item *it;
            if(rte_mempool_get(pool,(void **)&it)<0){
                alloc_fail++;
                if(rate){offered++;drops++;} /* finite capacity: explicit offered-arrival loss */
                break;
            }
            it->due=due;it->first=now;it->stage=0;it->magic=MAGIC;
            pending[n]=(struct rte_event){.flow_id=offered%flows,.queue_id=0,.sched_type=sched,
                .op=RTE_EVENT_OP_NEW,.event_type=RTE_EVENT_TYPE_CPU,.priority=RTE_EVENT_DEV_PRIORITY_NORMAL,.event_ptr=it};
            if(now-due>producer_late_max)producer_late_max=now-due;
            offered++;n++;
        }
        if(n){unsigned k=rte_event_enqueue_new_burst(0,workers,pending,n);
            if(k<n)producer_retries++;
            accepted+=k;n-=k;
            if(n)memmove(pending,pending+k,n*sizeof(*pending));
        }else rte_pause();
    }
    /* Pending or never-materialized scheduled arrivals count as drops, not zero latency. */
    for(unsigned i=0;i<n;i++)rte_mempool_put(pool,pending[i].event_ptr);
    drops+=n;
    if(rate && offered<total){drops+=total-offered;offered=total;}
    atomic_store(&produced,1);
    return 0;
}
static int clock_fn(void *arg) {
    (void)arg;
    for(int i=1;i<=1000;i++){
        while(atomic_load_explicit(&clock_request,memory_order_acquire)!=i)rte_pause();
        remote_clock=rte_rdtsc_precise();
        atomic_store_explicit(&clock_reply,i,memory_order_release);
    }return 0;
}
static void check_clock(unsigned cpu) {
    atomic_store(&clock_request,0);atomic_store(&clock_reply,0);
    rte_eal_remote_launch(clock_fn,NULL,cpu);
    int64_t bestlo=INT64_MIN,besthi=INT64_MAX;uint64_t minrtt=UINT64_MAX;int bad=0;
    for(int i=1;i<=1000;i++){
        uint64_t before=rte_rdtsc_precise();atomic_store_explicit(&clock_request,i,memory_order_release);
        while(atomic_load_explicit(&clock_reply,memory_order_acquire)!=i)rte_pause();
        uint64_t after=rte_rdtsc_precise();
        int64_t lo=(int64_t)(remote_clock-after),hi=(int64_t)(remote_clock-before);
        if(after-before<minrtt){minrtt=after-before;bestlo=lo;besthi=hi;}
        if(remote_clock<before || remote_clock>after)bad++;
    }
    rte_eal_wait_lcore(cpu);
    printf("CLOCK {\"cpu\":%u,\"samples\":1000,\"outside_bracket\":%d,\"best_offset_low_cycles\":%"PRId64",\"best_offset_high_cycles\":%"PRId64",\"best_rtt_cycles\":%"PRIu64"}\n",cpu,bad,bestlo,besthi,minrtt);
}
static void check(int ret,const char *what) { if(ret<0)rte_exit(EXIT_FAILURE,"%s: %d\n",what,ret); }
int main(int argc,char **argv){
    if(argc==2 && !strcmp(argv[1], "--selftest")) {
        hz=1000000000;static struct hist h;
        uint64_t vals[]={1,10,100,1000,10000,100000,1000000,10000000,100000000,1000000000};
        for(unsigned i=0;i<10;i++)add(&h,vals[i]);
        if(h.count!=10 || h.max!=1000000000 || quantile(&h,.5)<10 || quantile(&h,.5)>10.04 || quantile(&h,.99)<1000000 || quantile(&h,.99)>1004000)return 1;
        for(unsigned exp=0;exp<64;exp++)for(unsigned f=0;f<256;f++) {
            uint64_t x=((uint64_t)1<<exp)+(((__uint128_t)f<<exp)/256);
            unsigned shift=exp>8?exp-8:0, idx=shift*256+(x>>shift);
            uint64_t u=hist_upper(idx);
            if(u<x || u-x>((UINT64_C(1)<<shift)-1))return 2;
        }
        puts("Histogram self-test passed");return 0;
    }
    int used=rte_eal_init(argc,argv);check(used,"EAL");argc-=used;argv+=used;
    for(int i=1;i<argc;i++){
        char *v=strchr(argv[i],'=');if(!v)rte_exit(1,"Expected --key=value\n");v++;
        if(!strncmp(argv[i],"--workers=",10)){workers=0;for(char *s=strtok(v,",");s;s=strtok(NULL,",")){if(workers==NW)rte_exit(1,"Too many workers\n");worker_cpus[workers++]=atoi(s);}}
        else if(!strncmp(argv[i],"--producer=",11))producer=atoi(v);
        else if(!strncmp(argv[i],"--service=",10))service=atoi(v);
        else if(!strncmp(argv[i],"--burst=",8))burst=atoi(v);
        else if(!strncmp(argv[i],"--flows=",8))flows=atoi(v);
        else if(!strncmp(argv[i],"--sequences=",12))sequences=atoi(v);
        else if(!strncmp(argv[i],"--rate=",7))rate=strtoull(v,NULL,10);
        else if(!strncmp(argv[i],"--seconds=",10))seconds=atof(v);
        else if(!strncmp(argv[i],"--priority=",11))priority=atoi(v);
        else if(!strncmp(argv[i],"--schedule=",11))sched=*v=='o'?RTE_SCHED_TYPE_ORDERED:RTE_SCHED_TYPE_PARALLEL;
        else rte_exit(1,"Unknown option %s\n",argv[i]);
    }
    if(!workers || burst<1 || burst>32 || seconds<=0 || !flows)rte_exit(1,"Invalid options\n");
    hz=rte_get_timer_hz();uint64_t t0=rte_get_timer_cycles(),n0=ns_now();usleep(100000);uint64_t n1=ns_now(),t1=rte_get_timer_cycles();
    printf("TIMEBASE {\"dpdk\":\"%s\",\"timer_hz\":%"PRIu64",\"tsc_hz\":%"PRIu64",\"observed_hz\":%.3f}\n",rte_version(),hz,rte_get_tsc_hz(),(t1-t0)*1e9/(n1-n0));
    check_clock(producer);for(unsigned i=0;i<workers;i++)check_clock(worker_cpus[i]);
    struct rte_event_dev_info info;check(rte_event_dev_info_get(0,&info),"info");
    printf("CAPS {\"driver\":\"%s\",\"max_enqueue\":%u,\"max_dequeue\":%u,\"max_ports\":%u,\"max_queues\":%u,\"capabilities\":%u}\n",info.driver_name,info.max_event_port_enqueue_depth,info.max_event_port_dequeue_depth,info.max_event_ports,info.max_event_queues,info.event_dev_cap);
    if(burst>info.max_event_port_enqueue_depth || burst>info.max_event_port_dequeue_depth)rte_exit(2,"Unsupported burst\n");
    uint32_t limit=4096;
    if(info.max_num_events>0 && (uint32_t)info.max_num_events<limit)rte_exit(2,"4096 event limit unsupported\n");
    if(info.max_event_port_enqueue_depth<32 || info.max_event_port_dequeue_depth<32)rte_exit(2,"32 port limit unsupported\n");
    struct rte_event_dev_config cfg={.nb_events_limit=limit,.nb_event_queues=2,.nb_event_ports=workers+1,
        .nb_event_queue_flows=flows,.nb_event_port_dequeue_depth=32,
        .nb_event_port_enqueue_depth=32};
    check(rte_event_dev_configure(0,&cfg),"configure");
    for(unsigned q=0;q<2;q++){
        struct rte_event_queue_conf qc={.nb_atomic_flows=flows,.nb_atomic_order_sequences=sequences,
           .schedule_type=sched,.priority=priority?(q?0:255):128};
        check(rte_event_queue_setup(0,q,&qc),"queue setup");
    }
    for(unsigned i=0;i<=workers;i++){
        struct rte_event_port_conf pc;check(rte_event_port_default_conf_get(0,i,&pc),"port default");
        pc.dequeue_depth=burst;pc.enqueue_depth=32;pc.new_event_threshold=limit;
        check(rte_event_port_setup(0,i,&pc),"port setup");
        if(i<workers){uint8_t qs[]={0,1},ps[]={128,128};if(priority){ps[0]=255;ps[1]=0;}
            if(rte_event_port_link(0,i,qs,ps,2)!=2)rte_exit(1,"port link\n");}
    }
    uint32_t sid;if(rte_event_dev_service_id_get(0,&sid)==0){
        check(rte_service_map_lcore_set(sid,service,1),"map service");check(rte_service_runstate_set(sid,1),"service runstate");
    }
    check(rte_event_dev_start(0),"start");
    pool=rte_mempool_create("arrival_pool",POOL,sizeof(struct item),32,0,NULL,NULL,NULL,NULL,0,0);
    if(!pool)rte_exit(1,"mempool\n");
    for(unsigned i=0;i<workers;i++){w[i].cpu=worker_cpus[i];w[i].port=i;check(rte_eal_remote_launch(worker_fn,&w[i],worker_cpus[i]),"launch worker");}
    check(rte_eal_remote_launch(producer_fn,NULL,producer),"launch producer");
    while(atomic_load(&ready)!=(int)workers+1)rte_pause();
    uint64_t wall0=ns_now();end=rte_get_timer_cycles()+(uint64_t)(seconds*hz);start=end-(uint64_t)(seconds*hz);
    uint64_t last=start;
    while(!atomic_load(&produced) && !atomic_load(&stop)){
        uint64_t now=rte_get_timer_cycles();if(now-last>hz){uint64_t c=0;for(unsigned i=0;i<workers;i++)c+=atomic_load(&published[i].v);printf("PROGRESS %.3f %"PRIu64"\n",(now-start)/(double)hz,c);fflush(stdout);last=now;}usleep(1000);
    }
    uint64_t drain_deadline=rte_get_timer_cycles()+10*hz;
    while(!atomic_load(&stop)){
        uint64_t c=0;for(unsigned i=0;i<workers;i++)c+=atomic_load(&published[i].v);
        if(c>=accepted)break;
        if(rte_get_timer_cycles()>drain_deadline){remaining=accepted-c;break;}usleep(1000);
    }
    atomic_store(&stop,1);rte_eal_mp_wait_lcore();uint64_t wall1=ns_now();
    static struct hist all,admitted,forward;uint64_t complete=0,window=0,invalid=0,backwards=0,retries=0;
    for(unsigned i=0;i<workers;i++){
        merge(&all,&w[i].end_to_end);merge(&admitted,&w[i].admitted);merge(&forward,&w[i].forward);
        complete+=w[i].completed;window+=w[i].window_completed;invalid+=w[i].invalid;backwards+=w[i].backwards;retries+=w[i].retries;
        printf("WORKER {\"cpu\":%u,\"completed\":%"PRIu64",\"stage0\":%"PRIu64",\"stage1\":%"PRIu64",\"enqueue_retries\":%"PRIu64",\"empty_polls\":%"PRIu64"}\n",w[i].cpu,w[i].completed,w[i].stages[0],w[i].stages[1],w[i].retries,w[i].empty);
    }
    printf("RESULT {\"offered\":%"PRIu64",\"accepted\":%"PRIu64",\"completed\":%"PRIu64",\"window_completed\":%"PRIu64",\"drops\":%"PRIu64",\"undrained\":%"PRIu64",\"invalid\":%"PRIu64",\"backwards\":%"PRIu64",\"rate\":%"PRIu64",\"seconds\":%.9f,\"measurement_and_drain_wall_seconds\":%.9f,\"producer_retries\":%"PRIu64",\"worker_retries\":%"PRIu64",\"allocation_failures\":%"PRIu64",\"max_producer_lateness_us\":%.9f,",offered,accepted,complete,window,drops,remaining,invalid,backwards,rate,seconds,(wall1-wall0)/1e9,producer_retries,retries,alloc_fail,producer_late_max*1e6/hz);
    print_hist("end_to_end",&all);printf(",");print_hist("first_attempt",&admitted);printf(",");print_hist("forward",&forward);printf("}\n");
    for(unsigned i=0;i<HB;i++)if(all.bins[i]||admitted.bins[i]||forward.bins[i])printf("HIST %u %"PRIu64" %"PRIu64" %"PRIu64" %"PRIu64"\n",i,hist_upper(i),all.bins[i],admitted.bins[i],forward.bins[i]);
    rte_event_dev_dump(0,stdout);rte_event_dev_stop(0);rte_event_dev_close(0);rte_mempool_free(pool);rte_eal_cleanup();
    return invalid || backwards || remaining || complete!=accepted || offered!=accepted+drops;
}
