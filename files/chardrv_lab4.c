#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/interrupt.h>
#include <linux/gpio.h>
#include <linux/bitops.h>
#include <linux/atomic.h>
#include <linux/mm.h>
#include <linux/io.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("RenatTOP");
MODULE_DESCRIPTION("Lab4: hrtimer + tasklet + GPIO IRQ + page-sized mmap");
MODULE_VERSION("1.0");

#define DRIVER_NAME    "chardrv_lab4"
#define CLASS_NAME     "chardrv_lab4"
#define DEVICE_COUNT   4
#define FRAG_SIZE      PAGE_SIZE   /* 4096 byte = page */

/* GPIO for RPi4 (base offset 512) */
#define GPIO_BASE         512
#define GPIO_INDICATOR    (GPIO_BASE + 22)
#define GPIO_TRIGGER      (GPIO_BASE + 27)

#define TIMER_PERIOD_MS   5000     /* hrtimer every 5s */
#define FLAG_CLEANUP_DUE  0

/* === Structures === */
struct data_chunk {
    struct list_head list;
    size_t len;
    int idx;
    void *page;
};

struct chardrv_dev {
    struct cdev cdev;
    struct list_head chunks;
    struct mutex lock;
    size_t total_size;
    int chunk_count;
    int minor;
};

static dev_t g_base_dev;
static int g_major;
static struct class *g_class;
static struct chardrv_dev g_devs[DEVICE_COUNT];

/* Hrtimer + tasklet */
static struct hrtimer cleanup_timer;
static struct tasklet_struct cleanup_tasklet;
static unsigned long cleanup_flags;

/* Time diagnostics */
static ktime_t last_timer_tick;
static ktime_t last_softirq_tick;
static atomic_t timer_count;
static atomic_t softirq_count;

/* GPIO IRQ */
static unsigned int gpio_irq;

static bool timer_enabled = true;
module_param(timer_enabled, bool, 0644);
MODULE_PARM_DESC(timer_enabled, "Enable hrtimer auto-cleanup (default: true)");

/* === Helpers === */
static void free_all_chunks(struct chardrv_dev *dev)
{
    struct data_chunk *c, *t;
    list_for_each_entry_safe(c, t, &dev->chunks, list) {
        list_del(&c->list);
        if (c->page)
            free_page((unsigned long)c->page);
        kfree(c);
    }
    dev->total_size = 0;
    dev->chunk_count = 0;
}

static bool any_device_has_data(void)
{
    int i;
    for (i = 0; i < DEVICE_COUNT; i++)
        if (g_devs[i].total_size > 0)
            return true;
    return false;
}

static void update_indicator(void)
{
    gpio_set_value(GPIO_INDICATOR, any_device_has_data() ? 1 : 0);
}

/* === File operations === */
static int chardrv_open(struct inode *inode, struct file *file)
{
    struct chardrv_dev *dev = container_of(inode->i_cdev, struct chardrv_dev, cdev);
    file->private_data = dev;
    if (file->f_flags & O_TRUNC) {
        mutex_lock(&dev->lock);
        free_all_chunks(dev);
        mutex_unlock(&dev->lock);
        update_indicator();
    }
    return 0;
}

static int chardrv_release(struct inode *inode, struct file *file)
{ return 0; }

static ssize_t chardrv_write(struct file *file, const char __user *buf,
                             size_t count, loff_t *ppos)
{
    struct chardrv_dev *dev = file->private_data;
    size_t remaining = count, copied = 0, to_copy;
    const char __user *ubuf = buf;
    struct data_chunk *chunk;

    mutex_lock(&dev->lock);
    while (remaining > 0) {
        chunk = kzalloc(sizeof(*chunk), GFP_KERNEL);
        if (!chunk) break;
        chunk->page = (void *)get_zeroed_page(GFP_KERNEL);
        if (!chunk->page) { kfree(chunk); break; }

        to_copy = min((size_t)FRAG_SIZE, remaining);
        if (copy_from_user(chunk->page, ubuf, to_copy)) {
            free_page((unsigned long)chunk->page);
            kfree(chunk);
            mutex_unlock(&dev->lock);
            return -EFAULT;
        }
        chunk->len = to_copy;
        chunk->idx = dev->chunk_count++;
        INIT_LIST_HEAD(&chunk->list);
        list_add_tail(&chunk->list, &dev->chunks);
        dev->total_size += to_copy;
        copied += to_copy;
        remaining -= to_copy;
        ubuf += to_copy;
    }
    *ppos += copied;
    mutex_unlock(&dev->lock);
    update_indicator();
    return copied;
}


static ssize_t chardrv_read(struct file *file, char __user *buf,
                            size_t count, loff_t *ppos)
{
    struct chardrv_dev *dev = file->private_data;
    struct data_chunk *chunk;
    loff_t pos = *ppos;
    size_t copied = 0, chunk_off, n;

    mutex_lock(&dev->lock);
    if (pos >= dev->total_size) {
        mutex_unlock(&dev->lock);
        return 0;
    }
    list_for_each_entry(chunk, &dev->chunks, list) {
        if (pos >= chunk->len) { pos -= chunk->len; continue; }
        chunk_off = pos; pos = 0;
        while (chunk_off < chunk->len && copied < count) {
            n = min(chunk->len - chunk_off, count - copied);
            if (copy_to_user(buf + copied,
                             (char *)chunk->page + chunk_off, n)) {
                mutex_unlock(&dev->lock);
                return -EFAULT;
            }
            copied += n;
            chunk_off += n;
        }
        if (copied >= count) break;
    }
    *ppos += copied;
    mutex_unlock(&dev->lock);
    return copied;
}

/* === Mmap: віддаємо фрагмент-сторінку напряму === */
static int chardrv_mmap(struct file *file, struct vm_area_struct *vma)
{
    struct chardrv_dev *dev = file->private_data;
    unsigned long size = vma->vm_end - vma->vm_start;
    unsigned long offset = vma->vm_pgoff << PAGE_SHIFT;
    struct data_chunk *chunk;
    loff_t pos = offset;
    int ret = -EINVAL;

    if (size > PAGE_SIZE) {
        pr_warn("%s: mmap size %lu > PAGE_SIZE\n", DRIVER_NAME, size);
        return -EINVAL;
    }

    mutex_lock(&dev->lock);
    list_for_each_entry(chunk, &dev->chunks, list) {
        if (pos < FRAG_SIZE) {
            unsigned long pfn = virt_to_phys(chunk->page) >> PAGE_SHIFT;
            if (remap_pfn_range(vma, vma->vm_start, pfn, size,
                                vma->vm_page_prot)) {
                ret = -EAGAIN;
            } else {
                pr_info("%s: mmap minor=%d chunk[%d] offset=%lu\n",
                        DRIVER_NAME, dev->minor, chunk->idx, offset);
                ret = 0;
            }
            mutex_unlock(&dev->lock);
            return ret;
        }
        pos -= FRAG_SIZE;
    }
    mutex_unlock(&dev->lock);
    pr_warn("%s: mmap offset %lu out of range\n", DRIVER_NAME, offset);
    return -EINVAL;
}

static const struct file_operations chardrv_fops = {
    .owner   = THIS_MODULE,
    .open    = chardrv_open,
    .release = chardrv_release,
    .read    = chardrv_read,
    .write   = chardrv_write,
    .mmap    = chardrv_mmap,
};

/* === Tasklet (softirq) === */
static void cleanup_tasklet_fn(unsigned long data)
{
    ktime_t now = ktime_get();
    s64 delta_us;

    if (!test_and_clear_bit(FLAG_CLEANUP_DUE, &cleanup_flags))
        return;

    delta_us = ktime_to_us(ktime_sub(now, last_softirq_tick));
    last_softirq_tick = now;
    atomic_inc(&softirq_count);

    pr_info("%s: [softirq #%d] interval since last = %lld us\n",
            DRIVER_NAME, atomic_read(&softirq_count), delta_us);

    if (any_device_has_data()) {
        int i, total = 0;
        for (i = 0; i < DEVICE_COUNT; i++) {
            mutex_lock(&g_devs[i].lock);
            if (g_devs[i].total_size > 0) {
                total += g_devs[i].total_size;
                free_all_chunks(&g_devs[i]);
            }
            mutex_unlock(&g_devs[i].lock);
        }
        update_indicator();
        pr_info("%s: cleared %d bytes from all devices\n",
                DRIVER_NAME, total);
    }
}

/* === Hrtimer callback === */
static enum hrtimer_restart timer_callback(struct hrtimer *t)
{
    ktime_t now = ktime_get();
    s64 delta_us = ktime_to_us(ktime_sub(now, last_timer_tick));
    last_timer_tick = now;
    atomic_inc(&timer_count);

    pr_info("%s: [hrtimer #%d] interval since last = %lld us\n",
            DRIVER_NAME, atomic_read(&timer_count), delta_us);

    if (timer_enabled) {
        set_bit(FLAG_CLEANUP_DUE, &cleanup_flags);
        tasklet_schedule(&cleanup_tasklet);
    }

    hrtimer_forward_now(t, ms_to_ktime(TIMER_PERIOD_MS));
    return HRTIMER_RESTART;
}


/* === GPIO IRQ handler === */
static irqreturn_t gpio_irq_handler(int irq, void *dev_id)
{
    pr_info("%s: [GPIO IRQ] falling edge detected\n", DRIVER_NAME);
    set_bit(FLAG_CLEANUP_DUE, &cleanup_flags);
    tasklet_schedule(&cleanup_tasklet);
    return IRQ_HANDLED;
}

/* === Init / Exit === */
static int __init lab4_init(void)
{
    int ret, i;
    dev_t devno;

    pr_info("%s: init start (FRAG_SIZE=%lu)\n", DRIVER_NAME, FRAG_SIZE);

    ret = alloc_chrdev_region(&g_base_dev, 0, DEVICE_COUNT, DRIVER_NAME);
    if (ret) return ret;
    g_major = MAJOR(g_base_dev);

    g_class = class_create(CLASS_NAME);
    if (IS_ERR(g_class)) { ret = PTR_ERR(g_class); goto err_chrdev; }

    for (i = 0; i < DEVICE_COUNT; i++) {
        INIT_LIST_HEAD(&g_devs[i].chunks);
        mutex_init(&g_devs[i].lock);
        g_devs[i].minor = i;
        cdev_init(&g_devs[i].cdev, &chardrv_fops);
        g_devs[i].cdev.owner = THIS_MODULE;
        devno = MKDEV(g_major, i);
        ret = cdev_add(&g_devs[i].cdev, devno, 1);
        if (ret) goto err_devs;
        device_create(g_class, NULL, devno, NULL, "chardrv_lab4_%d", i);
    }
    pr_info("%s: %d devices created (major=%d)\n",
            DRIVER_NAME, DEVICE_COUNT, g_major);

    /* GPIO */
    ret = gpio_request(GPIO_INDICATOR, "lab4_indicator");
    if (ret) goto err_devs;
    gpio_direction_output(GPIO_INDICATOR, 0);

    ret = gpio_request(GPIO_TRIGGER, "lab4_trigger");
    if (ret) goto err_gpio_out;
    gpio_direction_input(GPIO_TRIGGER);

    gpio_irq = gpio_to_irq(GPIO_TRIGGER);
    ret = request_irq(gpio_irq, gpio_irq_handler,
                      IRQF_TRIGGER_FALLING, DRIVER_NAME, NULL);
    if (ret) goto err_gpio_in;

    pr_info("%s: GPIO%d=output, GPIO%d=input(IRQ=%d)\n",
            DRIVER_NAME, GPIO_INDICATOR - GPIO_BASE,
            GPIO_TRIGGER - GPIO_BASE, gpio_irq);

    /* Tasklet */
    tasklet_init(&cleanup_tasklet, cleanup_tasklet_fn, 0);

    /* Hrtimer */
    hrtimer_init(&cleanup_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
    cleanup_timer.function = timer_callback;
    last_timer_tick = ktime_get();
    last_softirq_tick = last_timer_tick;
    hrtimer_start(&cleanup_timer, ms_to_ktime(TIMER_PERIOD_MS), HRTIMER_MODE_REL);

    pr_info("%s: hrtimer started, period=%dms\n", DRIVER_NAME, TIMER_PERIOD_MS);
    pr_info("%s: init OK\n", DRIVER_NAME);
    return 0;

err_gpio_in:
    gpio_free(GPIO_TRIGGER);
err_gpio_out:
    gpio_free(GPIO_INDICATOR);
err_devs:
    while (--i >= 0) {
        device_destroy(g_class, MKDEV(g_major, i));
        cdev_del(&g_devs[i].cdev);
    }
    class_destroy(g_class);
err_chrdev:
    unregister_chrdev_region(g_base_dev, DEVICE_COUNT);
    return ret;
}

static void __exit lab4_exit(void)
{
    int i;
    pr_info("%s: exit start\n", DRIVER_NAME);

    hrtimer_cancel(&cleanup_timer);
    tasklet_kill(&cleanup_tasklet);
    free_irq(gpio_irq, NULL);
    gpio_free(GPIO_TRIGGER);
    gpio_set_value(GPIO_INDICATOR, 0);
    gpio_free(GPIO_INDICATOR);

    for (i = 0; i < DEVICE_COUNT; i++) {
        device_destroy(g_class, MKDEV(g_major, i));
        cdev_del(&g_devs[i].cdev);
        free_all_chunks(&g_devs[i]);
    }
    class_destroy(g_class);
    unregister_chrdev_region(g_base_dev, DEVICE_COUNT);

    pr_info("%s: hrtimer ticks=%d, softirq runs=%d\n",
            DRIVER_NAME, atomic_read(&timer_count), atomic_read(&softirq_count));
    pr_info("%s: exit OK\n", DRIVER_NAME);
}

module_init(lab4_init);
module_exit(lab4_exit);
