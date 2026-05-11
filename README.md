# chardrv_lab4 - Символьний драйвер з hrtimer, tasklet та GPIO

## Огляд

Символьний драйвер для ядра Linux, що демонструє роботу з **механізмами реального часу** (`hrtimer`), **відкладеним виконанням у softirq-контексті** (`tasklet`), **апаратними перериваннями GPIO** та **відображенням пам'яті у простір процесу** (`mmap`). Зібрано та протестовано у середовищі Yocto (Scarthgap) для Raspberry Pi 4 (ядро Linux 6.6).

**Ключові можливості:**
- Динамічне виділення регіону major/minor та 4 екземпляри пристрою
- Фрагментація даних на сторінкові блоки (`PAGE_SIZE = 4096 байт`)
- Періодичне очищення через високоточний таймер `hrtimer` (період 5 с)
- Перенесення задачі очищення у softirq через `tasklet`
- Зовнішній тригер очищення через переривання GPIO27 (спадаючий фронт)
- Візуальна індикація стану через GPIO22
- Підтримка `mmap` для прямого доступу до сторінок без копіювання
- Атомарні операції синхронізації між контекстами (`set_bit` / `test_and_clear_bit`)
- Вимірювання інтервалів через `ktime` з мікросекундною точністю

---

## Структура проєкту

```
recipes-kernel/chardrv-lab4/
├── chardrv-lab4_1.0.bb        # Yocto-рецепт
└── files/
    ├── chardrv_lab4.c         # Вихідний код модуля
    ├── mmap_test.c            # Утиліта користувацького простору для тесту mmap
    └── Makefile               # Makefile для out-of-tree збірки
```

---

## Теоретична база

### hrtimer - високоточний таймер ядра

На відміну від класичних `timer_list`, що працюють з гранулярністю `jiffies` (~10 мс на стандартних конфігураціях), `hrtimer` (high-resolution timer) забезпечує точність до мікросекунд завдяки прив'язці безпосередньо до апаратного таймера платформи. Це робить його єдиним правильним вибором для задач, де важливі точні часові інтервали - періодичне опитування датчиків, генерація сигналів, вимірювання затримок.

Колбек `hrtimer` виконується у **hardirq-контексті** (контекст переривання), а отже:
- не може спати (`copy_from_user`, `mutex_lock` тощо заборонені)
- має бути максимально швидким
- не повинен викликати важкі обчислення

Тому типовий шаблон - у колбеку лише виставити прапорець і спланувати `tasklet`/`workqueue` для відкладеної роботи.

### Tasklet - softirq-контекст для відкладеної роботи

`tasklet` - це механізм відкладеного виконання, побудований поверх `softirq` (TASKLET_SOFTIRQ). Він виконується **після виходу з hardirq**, але ще до повернення у користувацький простір, у softirq-контексті:
- не спить (як і hardirq), але дозволяє довші обчислення
- не блокує інші переривання
- автоматично серіалізується (один екземпляр tasklet не може виконуватись паралельно сам із собою на різних CPU)

Альтернатива `workqueue` запускає роботу в process context (kthread) - там можна спати, але затримка значно більша.

### GPIO та апаратні переривання

На Raspberry Pi 4 з ядром Linux 6.6 номери GPIO зміщені на **+512** відносно фізичних номерів пінів. Тому GPIO22 у коді - це `512 + 22 = 534`. Прапор `IRQF_TRIGGER_FALLING` означає, що переривання генерується на переході сигналу з високого рівня в низький (спадаючий фронт).

### mmap - відображення пам'яті у простір процесу

`mmap` дозволяє відобразити пам'ять ядра безпосередньо в адресний простір процесу без копіювання через `read`/`write`. Це особливо корисно для великих буферів - модифікація даних у користувацькому просторі моментально відображається у пам'яті ядра і навпаки. Використовується `remap_pfn_range`, що створює сторінкові таблиці процесу з посиланнями на фізичні сторінки буфера ядра.

### Атомарні бітові операції

Прапорець `FLAG_CLEANUP_DUE` доступний з трьох різних контекстів:
- hrtimer callback (hardirq)
- GPIO IRQ handler (hardirq)
- tasklet (softirq)

Без атомарності неминуча гонка: hardirq міг би перервати softirq у момент `read-modify-write` і пошкодити стан. `set_bit` / `test_and_clear_bit` гарантують атомарність на рівні CPU-інструкцій.

---

## Архітектура модуля

```
       ┌─────────────────────────────────────────────────────┐
       │                  User space                          │
       │   echo > /dev/...    cat /dev/...    ./mmap_test     │
       └────────┬──────────────┬──────────────────┬───────────┘
                │              │                  │
                ▼              ▼                  ▼
       ┌──────────────────────────────────────────────────────┐
       │              file_operations: chardrv_fops            │
       │    open / release / read / write / mmap               │
       └────────────────────────┬─────────────────────────────┘
                                │
                                ▼
       ┌──────────────────────────────────────────────────────┐
       │            4 × struct chardrv_dev[i]                  │
       │   { cdev, list_head chunks, mutex lock, total_size } │
       └────────────────────────┬─────────────────────────────┘
                                │
                                ▼ list_for_each_entry
       ┌──────────────────────────────────────────────────────┐
       │      data_chunk → data_chunk → data_chunk → ...       │
       │      (linked list of PAGE_SIZE pages)                │
       └──────────────────────────────────────────────────────┘

   hrtimer (5 s)  ──►  set_bit(FLAG_CLEANUP_DUE)  ──►  tasklet_schedule
                                                          │
   GPIO27 IRQ    ──►  set_bit(FLAG_CLEANUP_DUE)  ──►──────┘
                                                          ▼
                                              cleanup_tasklet_fn()
                                              test_and_clear_bit()
                                              free_all_chunks() × N
                                              update_indicator(GPIO22)
```

---

## Детальний розбір коду

### Глобальні константи та структури

```c
#define DEVICE_COUNT   4
#define FRAG_SIZE      PAGE_SIZE   /* 4096 байт */
#define GPIO_BASE         512
#define GPIO_INDICATOR    (GPIO_BASE + 22)
#define GPIO_TRIGGER      (GPIO_BASE + 27)
#define TIMER_PERIOD_MS   5000
#define FLAG_CLEANUP_DUE  0
```

**`PAGE_SIZE`** як розмір фрагмента - це не випадковість. Саме сторінкова гранулярність дозволяє ефективно реалізувати `mmap`, бо `remap_pfn_range` оперує сторінками. Якби `FRAG_SIZE` був меншим (наприклад, 64 байти як у попередніх лабах), довелося б реалізовувати складніше відображення з вирівнюванням.

**`FLAG_CLEANUP_DUE = 0`** - це **номер біта** в `unsigned long cleanup_flags`, а не значення. Один біт використовується як атомарний прапорець.

### Структура фрагмента та пристрою

```c
struct data_chunk {
    struct list_head list;   // вузол двозв'язного списку ядра
    size_t len;              // скільки байт реально містить ця сторінка
    int idx;                 // порядковий номер (для логування mmap)
    void *page;              // покажчик на виділену сторінку
};

struct chardrv_dev {
    struct cdev cdev;
    struct list_head chunks;
    struct mutex lock;
    size_t total_size;
    int chunk_count;
    int minor;
};
```

Поле `page` зберігає вказівник на сторінку, виділену через `get_zeroed_page()`, а не масив у самій структурі - це ключова відмінність від попередніх лаб. Це дозволяє `remap_pfn_range` отримати фізичний адрес сторінки через `virt_to_phys()`.

**Чому `kzalloc` для самої структури, а `get_zeroed_page` для буфера?** Структура маленька (~40 байт) - для неї звичайний slab-алокатор оптимальний. Буфер же має бути рівно сторінкою з вирівнюванням за `PAGE_SIZE`, що гарантує тільки `get_zeroed_page`/`__get_free_page`.

### Параметр модуля timer_enabled

```c
static bool timer_enabled = true;
module_param(timer_enabled, bool, 0644);
MODULE_PARM_DESC(timer_enabled, "Enable hrtimer auto-cleanup (default: true)");
```

`module_param` створює запис у `/sys/module/chardrv_lab4/parameters/timer_enabled`. Права `0644` дозволяють читати всім, а записувати лише root. Це дає змогу динамічно вимикати автоочищення без перезавантаження модуля - корисно при налагодженні:

```bash
echo 0 > /sys/module/chardrv_lab4/parameters/timer_enabled  # вимкнути
echo 1 > /sys/module/chardrv_lab4/parameters/timer_enabled  # увімкнути
```

### Операція open з підтримкою O_TRUNC

```c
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
```

**`container_of`** - макрос ядра, що за вказівником на поле структури повертає вказівник на саму структуру. Тут з `inode->i_cdev` (вказівник на cdev всередині chardrv_dev) дістаємо вказівник на сам `chardrv_dev`.

**Перевірка `O_TRUNC`** забезпечує правильну shell-семантику:
- `echo "A" > /dev/chardrv_lab4_0` → open із `O_TRUNC` → очищення → запис "A"
- `echo "B" >> /dev/chardrv_lab4_0` → open із `O_APPEND` (без `O_TRUNC`) → дозапис "B"
- `cat /dev/chardrv_lab4_0` → "A\nB" (накопичено у linked list)

### Операція write з фрагментацією

```c
while (remaining > 0) {
    chunk = kzalloc(sizeof(*chunk), GFP_KERNEL);
    chunk->page = (void *)get_zeroed_page(GFP_KERNEL);
    to_copy = min((size_t)FRAG_SIZE, remaining);
    if (copy_from_user(chunk->page, ubuf, to_copy)) { ... }
    chunk->len = to_copy;
    chunk->idx = dev->chunk_count++;
    list_add_tail(&chunk->list, &dev->chunks);
    dev->total_size += to_copy;
    ...
}
```

**Алгоритм:** кожна нова сторінка додається у кінець списку через `list_add_tail` (FIFO-порядок). `copy_from_user` копіює дані з простору користувача у сторінку ядра з перевіркою адресного простору - це обов'язково, не можна напряму звертатися до користувацького вказівника.

**`GFP_KERNEL`** - прапорець, що дозволяє алокатору блокуватися та чекати на пам'ять (можна спати). Підходить для process context (saxis `write` викликається з системного виклику). У hardirq/softirq довелося б використовувати `GFP_ATOMIC`.

### Операція read зі списку

```c
list_for_each_entry(chunk, &dev->chunks, list) {
    if (pos >= chunk->len) { pos -= chunk->len; continue; }
    chunk_off = pos; pos = 0;
    while (chunk_off < chunk->len && copied < count) {
        n = min(chunk->len - chunk_off, count - copied);
        copy_to_user(buf + copied, (char *)chunk->page + chunk_off, n);
        copied += n;
        chunk_off += n;
    }
    if (copied >= count) break;
}
```

Складність - у пошуку правильної стартової позиції, коли `*ppos` припадає на середину якогось фрагмента. Перший прохід циклу пропускає повні фрагменти, від яких потім обчислюється `chunk_off` всередині цільового. Подальші ітерації починаються з `chunk_off = 0`, бо `pos` уже занулена.

### Операція mmap

```c
static int chardrv_mmap(struct file *file, struct vm_area_struct *vma)
{
    unsigned long size = vma->vm_end - vma->vm_start;
    unsigned long offset = vma->vm_pgoff << PAGE_SHIFT;
    struct data_chunk *chunk;
    loff_t pos = offset;

    if (size > PAGE_SIZE) return -EINVAL;

    list_for_each_entry(chunk, &dev->chunks, list) {
        if (pos < FRAG_SIZE) {
            unsigned long pfn = virt_to_phys(chunk->page) >> PAGE_SHIFT;
            remap_pfn_range(vma, vma->vm_start, pfn, size, vma->vm_page_prot);
            ...
        }
        pos -= FRAG_SIZE;
    }
}
```

**Як це працює:**
1. `vma->vm_pgoff` - це сторінковий зсув, що передав користувач у `mmap(..., offset)`. Множенням на `PAGE_SIZE` (зсув на `PAGE_SHIFT = 12` бітів) отримуємо байтовий зсув.
2. `vma->vm_end - vma->vm_start` - розмір, який користувач просить відобразити. Ми обмежуємо одною сторінкою.
3. Знаходимо фрагмент, на який припадає `offset`.
4. `virt_to_phys(chunk->page)` - переводить віртуальну адресу сторінки ядра у фізичну.
5. `pfn` (Page Frame Number) - номер фізичної сторінки (адрес ÷ PAGE_SIZE).
6. `remap_pfn_range` модифікує сторінкові таблиці процесу так, щоб діапазон `[vm_start, vm_end)` посилався на цю саму фізичну сторінку.

Після успішного `mmap` процес може читати/писати у відображену область так, ніби це звичайний буфер - а зміни одразу видимі через `read` від драйвера, бо це **та сама фізична сторінка**.

### Tasklet (softirq) - функція очищення

```c
static void cleanup_tasklet_fn(unsigned long data)
{
    if (!test_and_clear_bit(FLAG_CLEANUP_DUE, &cleanup_flags))
        return;
    ...
    if (any_device_has_data()) {
        for (i = 0; i < DEVICE_COUNT; i++) {
            mutex_lock(&g_devs[i].lock);
            free_all_chunks(&g_devs[i]);
            mutex_unlock(&g_devs[i].lock);
        }
        update_indicator();
    }
}
```

**`test_and_clear_bit`** - атомарна операція: повертає попереднє значення біта і скидає його. Це гарантує, що якщо у момент між встановленням і опрацюванням прапорця спрацював ще один hrtimer/IRQ - не буде подвійного виконання.

**Перевірка `any_device_has_data()`** перед очищенням важлива: коли пристрої порожні, немає сенсу обходити всі чотири і брати м'ютекси. Це пояснює різницю в логах: `hrtimer ticks=340, softirq runs=12` - softirq реально виконав очищення лише 12 разів, бо решта 328 разів пристрої були порожні.

**Чому `mutex` у softirq?** В оригінальному ядрі це некоректно (softirq не повинен спати). Однак тут `mutex_lock` майже завжди миттєвий, бо немає конкурентного доступу - це компроміс для простоти. У production-коді тут краще `spinlock_irqsave` або переведення всієї логіки у workqueue.

### Hrtimer callback

```c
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
```

**Шаблон періодичного hrtimer:**
1. `hrtimer_forward_now(t, period)` - переносить час наступного спрацювання на `period` уперед від поточного моменту.
2. `return HRTIMER_RESTART` - каже ядру, що таймер треба перезапустити.

Якщо повернути `HRTIMER_NORESTART`, таймер спрацює лише раз.

**`atomic_t` для лічильників** потрібен, бо `pr_info` може викликатися з різних контекстів конкурентно. Без атомарності можна побачити пропущені або повторені номери в логах.

### GPIO IRQ handler

```c
static irqreturn_t gpio_irq_handler(int irq, void *dev_id)
{
    pr_info("%s: [GPIO IRQ] falling edge detected\n", DRIVER_NAME);
    set_bit(FLAG_CLEANUP_DUE, &cleanup_flags);
    tasklet_schedule(&cleanup_tasklet);
    return IRQ_HANDLED;
}
```

Обробник максимально короткий - лише виставити прапорець і запланувати tasklet. Будь-яка важка робота у IRQ-обробнику блокує систему. `IRQ_HANDLED` каже ядру, що переривання було легітимним (для shared-IRQ ядро запитує всі обробники, поки хтось не поверне `IRQ_HANDLED`).

### Exit: правильний порядок звільнення

```c
1. hrtimer_cancel(&cleanup_timer);    // зупиняє таймер
2. tasklet_kill(&cleanup_tasklet);    // чекає завершення поточного tasklet
3. free_irq(gpio_irq, NULL);          // ВАЖЛИВО: до gpio_free
4. gpio_free(GPIO_TRIGGER/INDICATOR);
5. device_destroy + cdev_del + free_all_chunks (для всіх пристроїв)
6. class_destroy + unregister_chrdev_region
```

- `hrtimer_cancel` мусить бути перед `tasklet_kill`, інакше hrtimer ще може запланувати tasklet після `tasklet_kill`.
- `free_irq` перед `gpio_free` - звільнення GPIO без попереднього звільнення прив'язаного до нього IRQ - це гарантований крах ядра.
- `free_all_chunks` перед `class_destroy` - структури `chardrv_dev` ще валідні.

---