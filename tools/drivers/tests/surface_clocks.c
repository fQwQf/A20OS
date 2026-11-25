/* Native clock protocol and real provider vote accounting; host MMIO only. */
#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <stdatomic.h>
#define CONFIG_SHARED_MMIO_OWNER 1
#include "../../../kernel/arch/aarch64/boards/surface-laptop-7/drivers/surface_clocks.c"
bus_type_t platform_bus;
static pthread_mutex_t host_lock=PTHREAD_MUTEX_INITIALIZER;
static uint32_t words[16],pll[8];static struct clock_state state;
static atomic_uint refs,calls,dependencies;static bool offline;
static volatile void *drop;
void mutex_init(mutex_t *m){memset(m,0,sizeof(*m));}
void mutex_lock(mutex_t *m){(void)m;assert(!pthread_mutex_lock(&host_lock));}
void mutex_unlock(mutex_t *m){(void)m;assert(!pthread_mutex_unlock(&host_lock));}
uint64_t shared_mmio_read(unsigned owner,const volatile void *p,unsigned width){assert(owner==1&&width==4);return *(volatile const uint32_t*)p;}
void shared_mmio_write(unsigned owner,volatile void *p,unsigned width,uint64_t value){assert(owner==1&&width==4);if(p!=drop)*(volatile uint32_t*)p=value;}
int device_add_dependency(device_t *consumer,device_t *provider){assert(consumer&&provider==&surface_clocks.dev);atomic_fetch_add(&dependencies,1);return 0;}
driver_endpoint_t *device_endpoint_get(const device_t *dev){assert(dev==&surface_clocks.dev);atomic_fetch_add(&refs,1);return (void*)1;}
void driver_endpoint_put(driver_endpoint_t *p){assert(p==(void*)1&&atomic_load(&refs));atomic_fetch_sub(&refs,1);}
int driver_protocol_begin(driver_endpoint_t *p,const struct driver_protocol_requirement *r,struct driver_protocol_access *a){
 assert(p==(void*)1&&r->id==CLOCK_PROTOCOL&&r->version==1&&r->ops_size==sizeof(operations));
 if(offline){memset(a,0,sizeof(*a));return -ENODEV;}
 *a=(struct driver_protocol_access){.endpoint=p,.device=&surface_clocks.dev,.ops=&operations};atomic_fetch_add(&calls,1);return 0;
}
void driver_protocol_end(struct driver_protocol_access *a){assert(a->endpoint==(void*)1&&atomic_load(&calls));atomic_fetch_sub(&calls,1);memset(a,0,sizeof(*a));}
/* Registration paths are linked by ASan global metadata. The vote tests use
 * an already published provider; unexpected registration is a test failure. */
void kfree(void *p){(void)p;assert(!"unexpected provider release");}
void *kcalloc(size_t n,size_t size){(void)n;(void)size;assert(!"unexpected provider allocation");return NULL;}
int device_probe_use_remove(device_t *dev){(void)dev;assert(!"unexpected probe");return -EINVAL;}
int device_add_resource_action(device_t *dev,void (*fn)(void*),void *ctx){(void)dev;(void)fn;(void)ctx;assert(!"unexpected resource registration");return -EINVAL;}
void *device_map_mmio(device_t *dev,int index){(void)dev;(void)index;assert(!"unexpected map");return NULL;}
int device_add_protocol(device_t *dev,const struct driver_protocol_descriptor *d){(void)dev;(void)d;assert(!"unexpected publication");return -EINVAL;}
static void setup(void){
 assert(!atomic_load(&refs)&&!atomic_load(&calls));memset(&state,0,sizeof(state));memset(words,0,sizeof(words));memset(pll,0,sizeof(pll));
 state.votes=(void*)words;state.pll=(void*)pll;mutex_init(&state.lock);surface_clocks.dev.drv_priv=&state;offline=false;drop=NULL;
}
struct concurrent {device_t dev;struct surface_clock_client c;};
static void *toggle(void *ctx){struct concurrent *p=ctx;assert(!surface_clock_get(&p->dev,&p->c));
 for(unsigned n=0;n<10000;n++){assert(!surface_clock_vote(&p->c,0x30,1,true));assert(!surface_clock_vote(&p->c,0x30,1,false));}
 assert(!surface_clock_put(&p->c));return NULL;
}
int main(void){
 setup();device_t keyboard={0},wifi={0},touchpad={0};struct surface_clock_client k={0},w={0},t={0};
 assert(!surface_clock_get(&keyboard,&k)&&!surface_clock_get(&wifi,&w)&&!surface_clock_get(&touchpad,&t));
 assert(atomic_load(&dependencies)==3&&atomic_load(&refs)==3);
 assert(!surface_clock_vote(&k,0x30,1,true)&&!surface_clock_vote(&w,0x30,1,true));
 assert(state.users[5][0]==2&&words[12]==1);
 assert(!surface_clock_vote(&w,0x30,1,true)&&state.users[5][0]==2);
 assert(!surface_clock_put(&k)&&words[12]==1&&state.users[5][0]==1);
 words[4]=1U<<19;assert(!surface_clock_vote(&t,0x10,0x87,true)&&!surface_clock_vote(&w,0x10,1U<<27,true));
 assert(!surface_clock_put(&w)&&words[12]==0&&(words[4]&0x87)==0x87&&!(words[4]&(1U<<27)));
 assert(!surface_clock_put(&t)&&words[4]==1U<<19&&!atomic_load(&refs));
 puts("PASS: keyboard/Wi-Fi share PLL; touchpad/Wi-Fi share a vote word without removing each other's clocks or firmware bits");
 setup();state.initial[5]=words[12]=1;
 assert(!surface_clock_get(&wifi,&w)&&!surface_clock_vote(&w,0x30,1,true)&&!surface_clock_put(&w)&&words[12]==1);
 setup();assert(!surface_clock_get(&wifi,&w));drop=&words[12];
 assert(surface_clock_vote(&w,0x30,1,true)==-EIO&&w.votes[5]==1&&state.users[5][0]==1);
 drop=NULL;assert(!surface_clock_vote(&w,0x30,1,true));drop=&words[12];
 assert(surface_clock_put(&w)==-EIO&&w.endpoint&&w.votes[5]&&atomic_load(&refs)==1);
 assert(remove_device(&surface_clocks.dev)==-EBUSY);drop=NULL;
 offline=true;assert(surface_clock_put(&w)==-ENODEV&&w.endpoint);
 offline=false;assert(!surface_clock_put(&w)&&!atomic_load(&refs)&&!words[12]);
 puts("PASS: firmware-on votes survive; ignored writes/offline provider retain cleanup ownership until a successful retry");
 setup();assert(!surface_clock_get(&wifi,&w));uint32_t status;pll[0]=1U<<31;
 assert(!surface_clock_read(&w,SURFACE_CLOCK_PLL,&status)&&status==(1U<<31));
 assert(surface_clock_read(&w,SURFACE_CLOCK_PLL+4,&status)==-EINVAL&&surface_clock_vote(&w,0,1,true)==-EINVAL);
 assert(!surface_clock_put(&w));
 struct concurrent a={0},b={0};pthread_t threads[2];
 assert(!pthread_create(&threads[0],NULL,toggle,&a)&&!pthread_create(&threads[1],NULL,toggle,&b));
 pthread_join(threads[0],NULL);pthread_join(threads[1],NULL);
 assert(!atomic_load(&refs)&&!atomic_load(&calls)&&!words[12]&&!state.users[5][0]);
 assert(!remove_device(&surface_clocks.dev));
 puts("PASS: native protocol scopes balance under 20000 concurrent acquire/release cycles; unsupported bits are rejected");
}
