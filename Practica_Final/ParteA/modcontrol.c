#include <linux/module.h>
#include <asm-generic/errno.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/gpio/consumer.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/list.h>
#include <linux/proc_fs.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/major.h>
#include <linux/pwm.h>
#include <linux/workqueue.h>
#include <linux/delay.h>

// GPIOs:

#define ALL_LEDS_ON 0x7
#define ALL_LEDS_OFF 0

#define MANUAL_DEBOUNCE

#define NR_GPIO_LEDS 3

const int led_gpio[NR_GPIO_LEDS] = {25, 27, 4};
struct gpio_desc *gpio_descriptors[NR_GPIO_LEDS]; // Leds

const int button_gpio[NR_GPIO_LEDS] = {22, 5, 6};
struct gpio_desc *desc_button[NR_GPIO_LEDS];
static int gpio_button_irqn[NR_GPIO_LEDS] = {-1, -1, -1};

static int led_state = ALL_LEDS_OFF;
static int led_used[NR_GPIO_LEDS];

static bool devices_ready = false;

// locks:

DEFINE_SPINLOCK(sp);
DEFINE_MUTEX(mutex);

// music:

#define PWM_DEVICE_NAME "pwmchip0"

struct pwm_device *pwm_device = NULL;
struct pwm_state pwm_state;

// procs:

static struct proc_dir_entry *proc_entry;

// devices:

unsigned int number_of_devices = 0;
#define DEVICE_NAME_MAX 40
// el prefijo del misc_device es "ledsw_" así que el límite es 40 + 6:
#define DEVICE_PREFIX "ledsw_"
#define TRUE_DEVICE_NAME_MAX 46

#define DEVICE_NAME "modcontrol"
#define CLASS_NAME "ledsw"

static dev_t start;
static struct cdev chardev;
static struct class *device_class = NULL;

struct custom_device_struct
{
  unsigned char cur_led_state; /* Estado del LED correspondiente */
  int switch_irq_n;            /* Línea de interrupción del pulsador asociado */
  struct gpio_desc *button_gpio;
  struct gpio_desc *led_gpio;
  char name[DEVICE_NAME_MAX];
  char device_name[TRUE_DEVICE_NAME_MAX];
  int led;

  struct device *device;
  dev_t major_minor;
  struct list_head links;
  unsigned int open_count;
};

LIST_HEAD(head_of_devices);

//

static const struct file_operations device_fops;
static irqreturn_t gpio_irq_handler(int irq, void *dev_id);

// 0 si va todo bien, negativo si no se puede añadir
static int create_custom_device(char *name)
{
  int err = 0;
  unsigned long flags;
  struct custom_device_struct *new_dev;
  int led = -1;
  int nombre_disponible = 1;
  struct custom_device_struct *item = NULL;
  struct list_head *cur_node = NULL;

  if (name[0] == '\0')
  {
    return -EINVAL;
  }

  if (mutex_lock_interruptible(&mutex))
  {
    return -EINTR;
  }

  if (number_of_devices >= NR_GPIO_LEDS)
  {
    printk(KERN_INFO "Modcontrol: Device number limit reached, can't add more\n");
    mutex_unlock(&mutex);
    return -ENOSPC;
  }

  // comprobar nombre disponible:

  list_for_each(cur_node, &head_of_devices)
  {
    item = list_entry(cur_node, struct custom_device_struct, links);
    if (strcmp(item->name, name) == 0)
      nombre_disponible = 0;
  }

  if (nombre_disponible == 0)
  {
    printk(KERN_INFO "Modcontrol: There already exists a device with name %s\n", name);
    mutex_unlock(&mutex);
    return -EINVAL;
  }

  // comprobar led disponible:

  for (int k = 0; k < NR_GPIO_LEDS; k++)
    if (led == -1 && led_used[k] == 0)
    {
      led = k;
      break;
    }

  if (led == -1)
  { // en teoría, no puede pasar
    mutex_unlock(&mutex);
    printk(KERN_INFO "Modcontrol: No leds available\n");
    return -ENOSPC;
  }

  new_dev = kzalloc(sizeof(*new_dev), GFP_KERNEL);

  if (new_dev == NULL)
  {
    mutex_unlock(&mutex);
    return -ENOMEM;
  }

  // init campos de new_dev
  if (strscpy(new_dev->name, name, sizeof(new_dev->name)) < 0)
  {
    // rechazar nombres demasiado largos
    kfree(new_dev);
    mutex_unlock(&mutex);
    return -EINVAL;
  }

  spin_lock_irqsave(&sp, flags);
  new_dev->cur_led_state = ((led_state >> led) & 1);
  spin_unlock_irqrestore(&sp, flags);

  new_dev->switch_irq_n = gpio_button_irqn[led];
  new_dev->button_gpio = desc_button[led];
  new_dev->led_gpio = gpio_descriptors[led];

  new_dev->led = led;
  new_dev->open_count = 0;

  new_dev->major_minor =
      MKDEV(MAJOR(start), MINOR(start) + led);

  snprintf(new_dev->device_name,
           sizeof(new_dev->device_name),
           "%s%s", DEVICE_PREFIX, new_dev->name);

  err = request_irq(
      new_dev->switch_irq_n,
      gpio_irq_handler,
      IRQF_TRIGGER_RISING,
      new_dev->device_name,
      new_dev);

  if (err)
  {
    kfree(new_dev);
    mutex_unlock(&mutex);
    return err;
  }

  new_dev->device = device_create(
      device_class,
      NULL,
      new_dev->major_minor,
      new_dev,
      "%s",
      new_dev->device_name);

  if (IS_ERR(new_dev->device))
  {
    err = PTR_ERR(new_dev->device);

    free_irq(new_dev->switch_irq_n, new_dev);

    kfree(new_dev);

    printk(KERN_INFO "Modcontrol: Error creating device: %i\n", err);

    mutex_unlock(&mutex);
    return err;
  }
  else
  {
    list_add_tail(&new_dev->links, &head_of_devices);

    number_of_devices++;
    led_used[led] = 1;

    printk(KERN_INFO "Modcontrol: New device created, name: %s\n", name);
  }

  mutex_unlock(&mutex);

  return err;
}

static int delete_custom_device(char *name)
{ // 0 si se borra el dispositivo encontrado
  struct device *device;
  struct device_data *ddata;
  struct custom_device_struct *item = NULL;
  struct list_head *cur_node = NULL;
  struct list_head *next_node = NULL;
  int ret = -EINVAL;
  dev_t start;

  if (mutex_lock_interruptible(&mutex))
  {
    return -EINTR;
  }

  list_for_each_safe(cur_node, next_node, &head_of_devices)
  {
    item = list_entry(cur_node, struct custom_device_struct, links);

    if (strcmp(item->name, name) == 0)
    {
      if (item->open_count > 0)
      {
        printk(KERN_INFO "Modcontrol: Cannot delete device %s , device is open\n", name);
        ret = -EBUSY;
        break;
      }
      else
      {
        free_irq(item->switch_irq_n, item);

        device_destroy(device_class, item->major_minor);

        list_del(cur_node);

        led_used[item->led] = 0;
        kfree(item);

        number_of_devices--;

        ret = 0;
        break;
      }
    }
  }

  mutex_unlock(&mutex);

  return ret;
}

static inline int set_pi_leds(unsigned int mask)
{
  int i;
  for (i = 0; i < NR_GPIO_LEDS; i++)
    gpiod_set_value(gpio_descriptors[i], (mask >> i) & 0x1);
  return 0;
}

void play_music()

    /* Interrupt handler for button **/
    static irqreturn_t gpio_irq_handler(int irq, void *dev_id)
{
#ifdef MANUAL_DEBOUNCE
  static unsigned long last_interrupt = 0;
  unsigned long diff = jiffies - last_interrupt;
  if (diff < 20)
    return IRQ_HANDLED;

  last_interrupt = jiffies;
#endif

  struct custom_device_struct *item = dev_id;
  int encendido = 0;
  int led_num;
  unsigned long flags;

  led_num = item->led;

  spin_lock_irqsave(&sp, flags);

  led_state ^= (1 << led_num);
  item->cur_led_state = (led_state >> led_num) & 1;

  if (led_state & (1 << led_num))
    encendido = 1;
  else
    encendido = 0;

  set_pi_leds(led_state);

  // melodía dependiendo del encendido o apagado

  spin_unlock_irqrestore(&sp, flags);

  return IRQ_HANDLED;
}

static ssize_t modcontrol_write(struct file *filp, const char __user *buf, size_t len, loff_t *off)
{

  char kbuf[DEVICE_NAME_MAX * 2];
  char name[DEVICE_NAME_MAX];
  int err;

  if ((*off) > 0)
    return 0;

  if (len >= sizeof(kbuf))
  {
    return -ENOMEM;
  }

  if (copy_from_user(kbuf, buf, len))
  {
    return -EFAULT;
  }

  kbuf[len] = '\0';

  if (sscanf(kbuf, "new %39s", name) == 1)
  {

    err = create_custom_device(name);

    if (err)
    {
      printk(KERN_INFO "Modcontrol: Unexpected error found when creating device\n");
      return err;
    }
  } // fin del "new"

  else if (sscanf(kbuf, "delete %39s", name) == 1)
  {

    err = delete_custom_device(name);

    if (err)
    {
      printk(KERN_INFO "Modcontrol: Unexpected error found when deleting device\n");
      return err;
    }
  }

  else
  {
    printk(KERN_INFO "Modcontrol: Unknown operation\n");
    return -EPERM;
  }

  (*off) += len;

  return len;
}

static ssize_t modcontrol_read(struct file *filp, char __user *buf, size_t len, loff_t *off)
{

  int n_bytes = 0; // bytes "escritos"

  char kbuf[DEVICE_NAME_MAX * NR_GPIO_LEDS + 2 * NR_GPIO_LEDS];
  char aux_kbuf[DEVICE_NAME_MAX + 1];

  struct custom_device_struct *item = NULL;
  struct list_head *cur_node = NULL;

  if ((*off) > 0)
    return 0;

  if (mutex_lock_interruptible(&mutex))
  {
    return -EINTR;
  }

  list_for_each(cur_node, &head_of_devices)
  {
    int n = 0;
    item = list_entry(cur_node, struct custom_device_struct, links);

    n = sprintf(aux_kbuf, "%s ", item->name);
    if (n_bytes + n < sizeof(kbuf))
    {
      // escribir en kbuf:
      for (int i = 0; i < n; i++)
      {
        kbuf[n_bytes + i] = aux_kbuf[i];
      }
      n_bytes = n_bytes + n;
    }
  }

  mutex_unlock(&mutex);

  if (len > n_bytes)
    len = n_bytes;

  if (copy_to_user(buf, kbuf, len))
  {
    return -EFAULT;
  }

  (*off) += len; /* Update the file pointer */

  return len;
}

static const struct proc_ops proc_entry_fops = {
    .proc_read = modcontrol_read,
    .proc_write = modcontrol_write,
};

static ssize_t device_write(struct file *filp, const char __user *buf, size_t len, loff_t *off) // dos posibilidades correctas: "0\n\0" o "0\0"
{
  struct custom_device_struct *item = filp->private_data;
  char kbuf[3];
  unsigned long flags;

  if ((*off) > 0)
    return 0;

  if (len > 2 || len == 0) // solo se permite 1 o 0, pero echo añade un \n
    return -EINVAL;

  if (copy_from_user(kbuf, buf, len))
  {
    return -EFAULT;
  }

  // 0\0

  if ((len == 2 && kbuf[1] != '\n') || !(kbuf[0] == '0' || kbuf[0] == '1'))
  {
    return -EINVAL; // no se cumplen las condiciones
  }

  if (kbuf[0] == '1')
  {
    spin_lock_irqsave(&sp, flags);

    item->cur_led_state = 1;
    led_state |= (1 << (item->led));
    set_pi_leds(led_state);

    spin_unlock_irqrestore(&sp, flags);
  }
  else
  {
    spin_lock_irqsave(&sp, flags);

    item->cur_led_state = 0;
    led_state &= (~(1 << (item->led)));
    set_pi_leds(led_state);

    spin_unlock_irqrestore(&sp, flags);
  }

  (*off) += len;

  return len;
}

static ssize_t device_read(struct file *filp, char __user *buf, size_t len, loff_t *off)
{
  int n_bytes = 2;
  unsigned long flags;
  struct custom_device_struct *item = filp->private_data;
  char kbuf[2];

  if (*off > 0)
    return 0;

  if (item == NULL)
    return -ENODEV;

  if (len == 0)
    return 0;

  if (len < n_bytes)
    return -EINVAL;

  spin_lock_irqsave(&sp, flags);

  if (item->cur_led_state == 0)
    kbuf[0] = '0';
  else
    kbuf[0] = '1';

  spin_unlock_irqrestore(&sp, flags);

  kbuf[1] = '\n';

  if (copy_to_user(buf, kbuf, n_bytes))
    return -EFAULT;

  (*off) += n_bytes;

  return n_bytes;
}

static int device_open(struct inode *inode, struct file *filp)
{
  struct device *device;
  struct custom_device_struct *item;

  if (mutex_lock_interruptible(&mutex))
    return -EINTR;

  if (!devices_ready)
  {
    mutex_unlock(&mutex);
    return -ENODEV;
  }
  device = class_find_device_by_devt(device_class, inode->i_rdev);

  if (device == NULL)
  {
    mutex_unlock(&mutex);
    return -ENODEV;
  }

  item = dev_get_drvdata(device);

  if (item == NULL)
  {
    put_device(device);
    mutex_unlock(&mutex);
    return -ENODEV;
  }

  item->open_count++;

  filp->private_data = item; // a partir de ahora, el device está en private_data del filp

  put_device(device);

  mutex_unlock(&mutex);

  return 0;
}

static int device_release(struct inode *inode, struct file *filp)
{
  struct custom_device_struct *item = filp->private_data; // ya ha sido abierto -> device en privados

  if (item == NULL)
    return -ENODEV;

  mutex_lock(&mutex);

  item->open_count--;

  mutex_unlock(&mutex);

  return 0;
}

static const struct file_operations device_fops = {
    .owner = THIS_MODULE,
    .write = device_write,
    .read = device_read,
    .open = device_open,
    .release = device_release,
};

static int init_chardevs()
{
  int err;

  err = alloc_chrdev_region(&start, 0, NR_GPIO_LEDS, DEVICE_NAME);

  if (err)
    return err;

  device_class = class_create(CLASS_NAME);
  if (IS_ERR(device_class))
  {
    err = PTR_ERR(device_class);
    goto error_class;
  }

  cdev_init(&chardev, &device_fops);

  chardev.owner = THIS_MODULE;

  err = cdev_add(&chardev, start, NR_GPIO_LEDS);

  if (err)
    goto error_add;

  return 0;

error_add:
  kobject_put(&chardev.kobj);
  class_destroy(device_class);

error_class:
  unregister_chrdev_region(start, NR_GPIO_LEDS);

  return err;
}

static int __init modcontrol_init(void)
{
  int err = 0;
  char gpio_str[10];
  unsigned int leds_reservados = 0;
  unsigned int botones_reservados = 0;

  struct custom_device_struct *item;
  struct custom_device_struct *next;

  // LEDS

  for (int i = 0; i < NR_GPIO_LEDS; i++)
  {
    snprintf(gpio_str, sizeof(gpio_str), "led_%d", i);

    if ((err = gpio_request(led_gpio[i], gpio_str)))
    {
      goto err_handle;
    }

    leds_reservados++;

    if (!(gpio_descriptors[i] = gpio_to_desc(led_gpio[i])))
    {
      err = -EINVAL;
      goto err_handle;
    }
    err = gpiod_direction_output(gpio_descriptors[i], 0);

    if (err)
      goto err_handle;
  }

  // BUTTONS

  for (int i = 0; i < NR_GPIO_LEDS; i++)
  {
    if ((err = gpio_request(button_gpio[i], "button")))
    {
      goto err_handle;
    }

    botones_reservados++;

    if (!(desc_button[i] = gpio_to_desc(button_gpio[i])))
    {
      err = -EINVAL;
      goto err_handle;
    }
    err = gpiod_direction_input(desc_button[i]);

    if (err)
      goto err_handle;
  }

  // Get the IRQ number for our GPIOs

  for (int i = 0; i < NR_GPIO_LEDS; i++)
  {
    gpio_button_irqn[i] = gpiod_to_irq(desc_button[i]);

    if (gpio_button_irqn[i] < 0)
    {
      err = gpio_button_irqn[i];
      goto err_handle;
    }
  }

  // INIT CHARDEV(s)

  err = init_chardevs();

  if (err)
  {
    goto err_handle;
  }

  // DEF ENTRY

  err = create_custom_device("def");

  if (err)
  {
    goto err_chardev;
  }

  // MODCONTROL ENTRY

  proc_entry = proc_create("modcontrol", 0666, NULL,
                           &proc_entry_fops);

  if (proc_entry == NULL)
  {
    err = -ENOMEM;
    goto err_default_device;
  }

  mutex_lock(&mutex);
  devices_ready = true;
  mutex_unlock(&mutex);

  return 0;

  // ERROR HANDLE

err_default_device:

  mutex_lock(&mutex);

  list_for_each_entry_safe(item, next, &head_of_devices, links)
  {
    free_irq(item->switch_irq_n, item);

    device_destroy(device_class, item->major_minor);

    gpiod_set_value(item->led_gpio, 0);

    list_del(&item->links);

    led_used[item->led] = 0;

    kfree(item);

    number_of_devices--;
  }

  mutex_unlock(&mutex);

err_chardev:

  cdev_del(&chardev);

  class_destroy(device_class);

  unregister_chrdev_region(start, NR_GPIO_LEDS);

err_handle:

  for (int j = 0; j < buttons_reserved; j++)
    gpio_free(button_gpio[j]);

  for (int j = 0; j < leds_reserved; j++)
    gpio_free(led_gpio[j]);

  return err;
}

static void __exit modcontrol_exit(void)
{
  // TO DO
}

module_init(modcontrol_init);
module_exit(modcontrol_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Modcontrol");