/*
 * Inter-VM Shared Memory PCI device.
 *
 * Author:
 *      Cam Macdonell <cam@cs.ualberta.ca>
 *
 * Based On: cirrus_vga.c
 *          Copyright (c) 2004 Fabrice Bellard
 *          Copyright (c) 2004 Makoto Suzuki (suzu)
 *
 *      and rtl8139.c
 *          Copyright (c) 2006 Igor Kovalenko
 *
 * This code is licensed under the GNU GPL v2.
 *
 * Contributions after 2012-01-13 are licensed under the terms of the
 * GNU GPL, version 2 or (at your option) any later version.
 */


 //hacked by IA33



//todo register custom_request_interrupt function to named shared memory table
//-at first device class registration function : ok



#pragma GCC diagnostic ignored "-Wstrict-prototypes"
#pragma GCC diagnostic ignored "-Wold-style-definition"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wmissing-prototypes"


#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qemu/cutils.h"
#include "hw/pci/pci.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "system/kvm.h"
#include "migration/blocker.h"
#include "migration/vmstate.h"
#include "qemu/error-report.h"
#include "qemu/event_notifier.h"
#include "qemu/module.h"
#include "qom/object_interfaces.h"
#include "chardev/char-fe.h"
#include "system/hostmem.h"
#include "qapi/visitor.h"
#include "hw/misc/ivshmem.h"
#include "qom/object.h"
#include "hw/pci/pci_device.h"

#if defined(__linux__ ) || defined(__unix__)
#include <pthread.h>
#include <semaphore.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <fcntl.h>
#else
#error "error"
//使用??? for Windows
#endif

#define IVSHMEM_DEBUG 0
#define IVSHMEM_DPRINTF(fmt, ...)                       \
    do {                                                \
        if (IVSHMEM_DEBUG) {                            \
            printf("IVSHMEM: " fmt, ## __VA_ARGS__);    \
        }                                               \
    } while (0)

#define TYPE_IVSHMEM_COMMON "ivshmem-common"
typedef struct IVShmemState IVShmemState;
DECLARE_INSTANCE_CHECKER(IVShmemState, IVSHMEM_COMMON,
                         TYPE_IVSHMEM_COMMON)

#define TYPE_IVSHMEM_PLAIN "ivshmem-plain"
DECLARE_INSTANCE_CHECKER(IVShmemState, IVSHMEM_PLAIN,
                         TYPE_IVSHMEM_PLAIN)

#define TYPE_IVSHMEM_DOORBELL "ivshmem-doorbell"
DECLARE_INSTANCE_CHECKER(IVShmemState, IVSHMEM_DOORBELL,
                         TYPE_IVSHMEM_DOORBELL)

#define TYPE_IVSHMEM "ivshmem"
DECLARE_INSTANCE_CHECKER(IVShmemState, IVSHMEM,
                         TYPE_IVSHMEM)


struct IVShmemState {
    PCIDevice parent_obj;
    HostMemoryBackend *hostmem;
    MemoryRegion ivshmem_mmio;   /* BAR 0 写的 */
    MemoryRegion *ivshmem_bar2;  /* BAR 2 */
    MemoryRegion ivshmem_reply; /* BAR4 客户写回执 */

};

static PCIDevice* g_dev = NULL;
static GPtrArray* g_event_queue = NULL;
#define geq_auto __attribute__((cleanup(mutex_cleanup)))
#define geq_guard(arr_ptr) mutex_lock(); \
                           geq_auto pthread_mutex_t* _placeholder = &geq_mutex; \
                           assert(arr_ptr != NULL);
                           
#ifdef __linux__
static pthread_mutex_t geq_mutex = PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP;
static sem_t g_geq_signal;
static sem_t g_reply_signal;
#elif defined(__unix)
static pthread_mutex_t geq_mutex;
static sem_t g_geq_signal;
static sem_t g_reply_signal;
#else
#error "error"
//使用??? for Windows
#endif




static void mutex_cleanup(pthread_mutex_t** p) {
  int ret = pthread_mutex_unlock(&geq_mutex);
  if(ret != 0) {
    printf("UB \n");
    abort();
  }
}

static void mutex_lock() {
  int ret = pthread_mutex_lock(&geq_mutex);
  if(ret != 0) {
    printf("UB \n");
    abort();
  }
}

//条件唤醒队列 给consumer,notifier用
static inline void geq_signal_wait() {
  sem_wait(&g_geq_signal);
}
static inline void geq_signal_notify() {
  sem_post(&g_geq_signal);
}

//条件唤醒队列 给consumer,notifier用 用于回应的(client-write back)
static inline void reply_signal_wait() {
  sem_wait(&g_reply_signal);
}
static inline void reply_signal_notify() {
  sem_post(&g_reply_signal);
}

static inline unsigned int geq_get_length(void) {
    geq_guard(g_event_queue);
    return g_event_queue->len;
}

//添加 在动态数组最后的
static inline void geq_push_ptr(unsigned long data)
{
    geq_guard(g_event_queue);
    unsigned long *p = malloc(sizeof(unsigned long));
    if (!p)
    {
        return;
    }
    *p = data;
    g_ptr_array_add(g_event_queue, p);
}

//借用第一个(index 0)数组的信息
static inline unsigned long* geq_borrow_ptr(void)
{
    geq_guard(g_event_queue);
    if (g_event_queue->len == 0)
    {
        return NULL;
    }
    return g_event_queue->pdata[0];
}

//free 第一个的 失败忽略 
static inline void geq_drop_ptr(void)
{
    geq_guard(g_event_queue);
    if (g_event_queue->len == 0)
    {
        return;
    }
    void *ptr = g_ptr_array_remove_index(g_event_queue, 0);
    free(ptr);
}


__attribute__((sysv_abi)) void custom_request_interrupt(unsigned long long offset,unsigned long long reserved,unsigned long long reserved1) {
  if (g_dev == NULL) {
    printf("[HACK] WARNING illegal interrupt request");
  }
  geq_push_ptr(offset);
  geq_signal_notify();
}

static inline void callonce_deinitialize_resources(IVShmemState* opaque) {
  g_dev = NULL; //其他不是因为设计的就是长期存在的
}

//this var represents whether the shared_v is readable
static volatile _Bool client_reply_v = 0;
static unsigned long* consume_shared_v = NULL;
static void* g_consume_event(void*) {
  if(g_dev == NULL) {
    printf("[HACK] ivshmem failed to initialize or did not initialize yet\n");
    abort();
  }
  while(1) {
    geq_signal_wait();
    consume_shared_v = geq_borrow_ptr();
    pci_set_irq(g_dev,1);
    __asm__ volatile ("mov $1,%%al \n\t lock xchgb %%al,%[var] \n\t" : [var]"=m"(client_reply_v) :
                                              : "al"); 
    pci_set_irq(g_dev,0); //make a pulse    
    reply_signal_wait();
  }
  return NULL;
}

static inline void callonce_initialize_resources(IVShmemState* opaque) {
  sem_init(&g_reply_signal,0,0);
  sem_init(&g_geq_signal,0,0);
#if defined(__unix__) && !defined(__linux__)
  pthread_mutexattr_t regardless_mutexattr;
  pthread_mutexattr_init(&regardless_mutexattr);
  pthread_mutexattr_settype(&regardless_mutexattr,PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&geq_mutex,&regardless_mutexattr);
#endif
  g_event_queue = g_ptr_array_new();
  if(g_event_queue == NULL)
    abort();
  g_dev ? abort() : (g_dev = &(opaque->parent_obj)); //do not init twice
#if defined(__linux__) || defined(__unix__)
  int fd;
  if (fd = shm_open("/custom-request-interrupt",O_CREAT|O_RDWR,0666),fd < 0)
    abort();
  if (ftruncate(fd,8) == -1)
    abort();
  char** mapped_ptr;
//actually it's a nested ptr,routine_t**  
  if (mapped_ptr = (char**)mmap(NULL,8,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0),(void*)mapped_ptr == MAP_FAILED)
    abort();
  *mapped_ptr = (char*)custom_request_interrupt;
  pthread_t consumer_thread;
  int ret = pthread_create(&consumer_thread,NULL,g_consume_event,NULL);
  if(ret != 0)
    abort();
  ret = pthread_detach(consumer_thread);
  if(ret != 0)
    abort();
#else
#error "error"
#endif    
  //时序问题 反正保证最后一定可以的flag是g_dev 不是 NULLPTR 其他的全部不行
}


//readonly,write has no side effect
static void ivshmem_io_write(void *opaque, hwaddr addr,uint64_t val, unsigned size){
  printf("[!!HACK!!] WARN DO NOT WRITE BAR0(no size effect) \n");
  return;
}



//client必须要等到接受中断后才可以看 并且只能从开头看 否则程序崩溃 UB 因为这个是非常重要的 即便是0也会严重影响整个程序的行为

//readonly
static uint64_t ivshmem_io_read(void *opaque, hwaddr addr,
                                unsigned size)
{
    //只能从开头读
    if(addr != 0) {
      printf("[!!HACK!!] illegal reading for BAR0 \n");
      abort();
    }
    //为什么这里是NULL 没有初始化就要abort 后面的reply写入没有初始化的也没有?
    //不同于write reply，read offset是非常重要的 绝大多数信息的持有者都是我们这边 客户端错误写了 我们可以判断并且忽略 那我错误地发送了呢?这种情况客户端不知道这个回应是否是合法的 并且整个操作都是非法的(从时序上来看 NULL压根就不可能 因为必须要等到客户端受到了中断后才可以读 没有受到中断不允许触发读) 需要abort 只需要在这里abort
    return consume_shared_v ? *consume_shared_v : printf("[!HACK!] FATAL ERROR read for a un-consumed queue \n"),abort(),0 ;
}
static const MemoryRegionOps ivshmem_mmio_ops = {
    .read = ivshmem_io_read,
    .write = ivshmem_io_write, // note 尝试NULL 因为这个确实没啥用
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 4,
        .max_access_size = 8,
    },
};



//因为是client回执的 host掌控大部分数据知道client的情况 所以如果客户端错误写 我们可以忽略

//rw
static uint64_t io_read_reply(void* opaque,hwaddr addr,unsigned size){
  if(addr != 0)
    return 0;
  return client_reply_v;
}

//rw
static void io_write_reply(void *opaque, hwaddr addr,uint64_t val, unsigned size)
{
  //只能从开头写4 字节
  if(addr != 0 || size != 4){
    printf("[HACK] MMIO-reply received an illegal write(no side effect)\n");
    return;
  }
  if(val == 0) {
    
    if(consume_shared_v == NULL) {
      printf("[HACK] illegal write,consumer not available (no side effect)\n");
      return;
    }
    __asm__ volatile ("mov $0,%%al \n\t lock xchgb %%al,%[var] \n\t" : [var]"=m"(client_reply_v) :
                                              : "al"); 
    geq_drop_ptr();
    consume_shared_v = NULL;
    reply_signal_notify();
    //todo 如果本身就没有消费你就先来了 打印警告(no side effect) 就是不需要去notify wait_client_writeback了 : ok
    //todo notify wait_client_writeback : ok
  }
}
static const MemoryRegionOps ivshmem_mmio_ops_reply = {
    .read = io_read_reply,
    .write = io_write_reply,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .impl = {
        .min_access_size = 4,
        .max_access_size = 4,
    },
};


/*
*/

static void ivshmem_reset(DeviceState *d)
{
    IVShmemState *s = IVSHMEM_COMMON(d);
}

static void ivshmem_common_realize(PCIDevice *dev, Error **errp)
{
    IVShmemState *s = IVSHMEM_COMMON(dev);
    uint8_t *pci_conf;

    pci_conf = dev->config;
    pci_conf[PCI_COMMAND] = PCI_COMMAND_IO | PCI_COMMAND_MEMORY;
    pci_conf[PCI_INTERRUPT_PIN] = 2; //分配IRQ2(0-3) 默认不会分配!
    memory_region_init_io(&s->ivshmem_mmio, OBJECT(s), &ivshmem_mmio_ops, s,
                          "ivshmem-mmio", 16);

    pci_register_bar(dev, 0, PCI_BASE_ADDRESS_SPACE_MEMORY | PCI_BASE_ADDRESS_MEM_TYPE_64 | PCI_BASE_ADDRESS_MEM_PREFETCH,
                     &s->ivshmem_mmio); //here, todo optimization for offset BAR resource,do CPU prefetchtx,using existing mem ptr + prefetch instead of

    memory_region_init_io(&s->ivshmem_reply, OBJECT(s), &ivshmem_mmio_ops_reply, s,
                          "ivshmem-mmio-reply", 16);

    pci_register_bar(dev, 4, PCI_BASE_ADDRESS_SPACE_MEMORY | PCI_BASE_ADDRESS_MEM_PREFETCH,
                     &s->ivshmem_reply);		     

    if (s->hostmem != NULL) {
        IVSHMEM_DPRINTF("using hostmem\n");

        s->ivshmem_bar2 = host_memory_backend_get_memory(s->hostmem);
        host_memory_backend_set_mapped(s->hostmem, true);
    }

    pci_register_bar(PCI_DEVICE(s), 2,
                     PCI_BASE_ADDRESS_SPACE_MEMORY |
                     PCI_BASE_ADDRESS_MEM_PREFETCH |
                     PCI_BASE_ADDRESS_MEM_TYPE_64,
                     s->ivshmem_bar2);
    callonce_initialize_resources(s);
}

static void ivshmem_exit(PCIDevice *dev)
{
    IVShmemState *s = IVSHMEM_COMMON(dev);
    if(s->hostmem && memory_region_is_mapped(s->ivshmem_bar2)) {
      host_memory_backend_set_mapped(s->hostmem, false);
    }
    callonce_deinitialize_resources(s);
}

static void ivshmem_common_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = ivshmem_common_realize;
    k->exit = ivshmem_exit;
    k->vendor_id = 0x1af4;
    k->device_id = 0x1110;
    k->class_id = PCI_CLASS_MEMORY_RAM;
    k->revision = 1;
    device_class_set_legacy_reset(dc, ivshmem_reset);
    set_bit(DEVICE_CATEGORY_MISC, dc->categories);
    dc->desc = "Inter-VM shared memory";
}

static const TypeInfo ivshmem_common_info = {
    .name          = TYPE_IVSHMEM_COMMON,
    .parent        = TYPE_PCI_DEVICE,
    .instance_size = sizeof(IVShmemState),
    .abstract      = true,
    .class_init    = ivshmem_common_class_init,
    .interfaces = (const InterfaceInfo[]) {
        { INTERFACE_CONVENTIONAL_PCI_DEVICE },
        { },
    },
};

static void ivshmem_plain_realize(PCIDevice *dev, Error **errp)
{
    IVShmemState *s = IVSHMEM_COMMON(dev);

    if (!s->hostmem) {
        error_setg(errp, "You must specify a 'memdev'");
        return;
    } else if (host_memory_backend_is_mapped(s->hostmem)) {
        error_setg(errp, "can't use already busy memdev: %s",
                   object_get_canonical_path_component(OBJECT(s->hostmem)));
        return;
    }

    ivshmem_common_realize(dev, errp);
}

static const Property ivshmem_plain_properties[] = {
    DEFINE_PROP_LINK("memdev", IVShmemState, hostmem, TYPE_MEMORY_BACKEND,
                     HostMemoryBackend *)
};

static void ivshmem_plain_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = ivshmem_plain_realize;
    device_class_set_props(dc, ivshmem_plain_properties);
}

static const TypeInfo ivshmem_plain_info = {
    .name          = TYPE_IVSHMEM_PLAIN,
    .parent        = TYPE_IVSHMEM_COMMON,
    .instance_size = sizeof(IVShmemState),
    .class_init    = ivshmem_plain_class_init,
};

static void ivshmem_doorbell_init(Object *obj)
{
    printf("[HACK] do not use doorbell \n");
    abort();
}

static void ivshmem_doorbell_realize(PCIDevice *dev, Error **errp)
{
    printf("[HACK] do not use doorbell \n");
    abort();
}

static void ivshmem_doorbell_class_init(ObjectClass *klass, const void *data)
{
    PCIDeviceClass *k = PCI_DEVICE_CLASS(klass);

    k->realize = ivshmem_doorbell_realize;
}

static const TypeInfo ivshmem_doorbell_info = {
    .name          = TYPE_IVSHMEM_DOORBELL,
    .parent        = TYPE_IVSHMEM_COMMON,
    .instance_size = sizeof(IVShmemState),
    .instance_init = ivshmem_doorbell_init,
    .class_init    = ivshmem_doorbell_class_init,
};

static void ivshmem_register_types(void)
{
    type_register_static(&ivshmem_common_info);
    type_register_static(&ivshmem_plain_info);
    type_register_static(&ivshmem_doorbell_info);
}

type_init(ivshmem_register_types)
