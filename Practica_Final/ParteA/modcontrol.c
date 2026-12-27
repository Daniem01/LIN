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

// locks:

DEFINE_SPINLOCK(sp);
DEFINE_MUTEX(mutex);

// music:

#define PWM_DEVICE_NAME "pwmchip0"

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
};

LIST_HEAD(head_of_devices);

//

static const struct file_operations device_fops;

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

  new_dev->major_minor =
      MKDEV(MAJOR(start), MINOR(start) + led);

  snprintf(new_dev->device_name,
           sizeof(new_dev->device_name),
           "%s%s", DEVICE_PREFIX, new_dev->name);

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

// TODO : añadir close / open
static int delete_custom_device(char *name)
{ // 0 si se borra el dispositivo encontrado
  struct custom_device_struct *item = NULL;
  struct list_head *cur_node = NULL;
  struct list_head *next_node = NULL;
  int ret = -EINVAL;

  if (mutex_lock_interruptible(&mutex))
  {
    return -EINTR;
  }

  list_for_each_safe(cur_node, next_node, &head_of_devices)
  {
    item = list_entry(cur_node, struct custom_device_struct, links);

    if (strcmp(item->name, name) == 0)
    {
      misc_deregister(&item->misc_dev);
      list_del(cur_node);

      led_used[item->led] = 0;
      kfree(item);

      number_of_devices--;

      ret = 0;
    }
  }

  mutex_unlock(&mutex);

  return ret;
}

/* Set led state to that specified by mask */
static inline int set_pi_leds(unsigned int mask)
{
  int i;
  for (i = 0; i < NR_GPIO_LEDS; i++)
    gpiod_set_value(gpio_descriptors[i], (mask >> i) & 0x1);
  return 0;
}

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

  int encendido = 0;
  int led_num = 0;
  unsigned long flags;

  while (led_num < NR_GPIO_LEDS && irq != gpio_button_irqn[led_num])
  {
    led_num++;
  }

  if (led_num >= NR_GPIO_LEDS)
  {
    printk(KERN_INFO "modcontrol: Unknown irq number: %d", irq);
    return IRQ_HANDLED;
  }

  spin_lock_irqsave(&sp, flags);

  led_state ^= (1 << led_num);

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

static ssize_t device_write(struct file *filp, const char __user *buf, size_t len, loff_t *off)
{

  if ((*off) > 0)
    return 0;

  // cosas por implementar...

  (*off) += len;

  return len;
}

static ssize_t device_read(struct file *filp, char __user *buf, size_t len, loff_t *off)
{

  int n_bytes = 0; // bytes "escritos"

  // cosas por implementar

  if (len > n_bytes)
    len = n_bytes;

  if (copy_to_user(buf, kbuf, len))
  {
    return -EFAULT;
  }

  (*off) += len; /* Update the file pointer */

  return len;
}

static const struct file_operations device_fops = {
    .owner = THIS_MODULE,
    .write = device_write,
    .read = device_read,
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
  int i, j;
  int err = 0;
  char gpio_str[10];
  unsigned int gpio_out_ok = 0;

  proc_entry = proc_create("modcontrol", 0666, NULL, &proc_entry_fops);
  if (proc_entry == NULL)
  {
    printk(KERN_INFO "Modlist: Can't create /proc entry\n");
    return -ENOMEM;
  }
  else
    printk(KERN_INFO "Modcontrol: Module loaded\n");

  for (i = 0; i < NR_GPIO_LEDS; i++)
  {
    /* Build string ID */
    sprintf(gpio_str, "led_%d", i);
    // Requesting the GPIO
    if ((err = gpio_request(led_gpio[i], gpio_str)))
    {
      pr_err("Failed GPIO[%d] %d request\n", i, led_gpio[i]);
      goto err_handle;
    }

    /* Transforming into descriptor **/
    if (!(gpio_descriptors[i] = gpio_to_desc(led_gpio[i])))
    {
      pr_err("GPIO[%d] %d is not valid\n", i, led_gpio[i]);
      err = -EINVAL;
      goto err_handle;
    }

    gpiod_direction_output(gpio_descriptors[i], 0);
  }

  for (int i = 0; i < NR_GPIO_LEDS; i++)
  {
    if ((err = gpio_request(button_gpio[i], "button")))
    {
      pr_err("ERROR: GPIO %d request\n", button_gpio[i]);
      goto err_handle;
    }
    /* Configure Button */
    if (!(desc_button[i] = gpio_to_desc(button_gpio[i])))
    {
      pr_err("GPIO %d is not valid\n", button_gpio[i]);
      err = -EINVAL;
      goto err_handle;
    }

    gpiod_direction_input(desc_button[i]);

    gpio_out_ok += 1;
  }

  /*
  ** The lines below are commented because gpiod_set_debounce is not supported
  ** in the Raspberry pi. Debounce is handled manually in this driver.
  */
#ifndef MANUAL_DEBOUNCE
  // Debounce the button with a delay of 200ms
  if (gpiod_set_debounce(desc_button, 200) < 0)
  {
    pr_err("ERROR: gpio_set_debounce - %d\n", GPIO_BUTTON);
    goto err_handle;
  }
#endif

  // Get the IRQ number for our GPIOs

  for (int i = 0; i < NR_GPIO_LEDS; i++)
  {
    gpio_button_irqn[i] = gpiod_to_irq(desc_button[i]);
    pr_info("IRQ Number = %d\n", gpio_button_irqn[i]);

    if (request_irq(gpio_button_irqn[i], // IRQ number
                    gpio_irq_handler,    // IRQ handler
                    IRQF_TRIGGER_RISING, // Handler will be called in raising edge
                    "button_leds",       // used to identify the device name using this IRQ
                    NULL))
    { // device id for shared IRQ
      pr_err("modcontrol: cannot register IRQ ");
      goto err_handle;
    }
  }

  set_pi_leds(ALL_LEDS_OFF);

  if (mutex_lock_interruptible(&mutex))
  {
    return -EINTR;
  }

  for (int k = 0; k < NR_GPIO_LEDS; k++)
  {
    led_used[k] = 0;
  }

  mutex_unlock(&mutex);

  return 0;
err_handle:
  for (j = 0; j < i; j++)
    gpiod_put(gpio_descriptors[j]);

  if (gpio_out_ok)
    for (int i = 0; i < gpio_out_ok; i++)
      gpiod_put(desc_button[i]);

  return err;
}

static void __exit modcontrol_exit(void)
{ // TO DO
  int i = 0;

  free_irq(gpio_button_irqn, NULL);
  set_pi_leds(ALL_LEDS_OFF);

  for (i = 0; i < NR_GPIO_LEDS; i++)
    gpiod_put(gpio_descriptors[i]);

  gpiod_put(desc_button);
}

module_init(modcontrol_init);
module_exit(modcontrol_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Modcontrol");