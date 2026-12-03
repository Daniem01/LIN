#include <linux/module.h>
#include <asm-generic/errno.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <asm-generic/errno.h>
#include <linux/gpio.h>
#include <linux/vmalloc.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/pwm.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include <linux/timer.h>
#include <linux/spinlock.h>
#include <linux/gpio/consumer.h>
#include <linux/math.h>
#include <linux/mm.h>

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("buzzer para práctica 5 Parte B");
MODULE_AUTHOR("Daniel Martin del Castillo y Daniel Manjon Caballero");

#define DEVICE_NAME "buzzer"
#define PWM_DEVICE_NAME "pwmchip0"
#define GPIO_BUTTON 22

#define MANUAL_DEBOUNCE

#define C4 26163
#define E4 32963
#define G4 39200
#define C5 52325

struct music_step
{
  unsigned int freq : 24; /* Frequency in centihertz */
  unsigned int len : 8;   /* Duration of the note */
};

#define MAX_STEPS (PAGE_SIZE / sizeof(struct music_step))
#define MAX_BEAT 1000
typedef enum
{
  BUZZER_STOPPED, /* Buzzer no reproduce nada (la melodía terminó o no ha comenzado) */
  BUZZER_PAUSED,  /* Reproducción pausada por el usuario */
  BUZZER_PLAYING  /* Buzzer reproduce actualmente la melodía */
} buzzer_state_t;

typedef enum
{
  REQUEST_START,  /* Usuario pulsó SW1 durante estado BUZZER_STOPPED */
  REQUEST_RESUME, /* Usuario pulsó SW1 durante estado BUZZER_PAUSED */
  REQUEST_PAUSE,  /* Usuario pulsó SW1 durante estado BUZZER_PLAYING */
  REQUEST_CONFIG, /* Usuario está configurando actualmente una nueva melodía vía /dev/buzzer  */
  REQUEST_NONE    /* Indicador de petición ya gestionada (a establecer por tarea diferida) */
} buzzer_request_t;

struct timer_list timerNota;

// cerrojo para protejer globales
DEFINE_SPINLOCK(sp);

struct work_struct work_request;

struct music_step *melody;

int beat = 120;

static struct music_step *next_note = NULL; /* Puntero a la siguiente nota de la melodía
                        actual  (solo alterado por tarea diferida) */

static buzzer_state_t buzzer_state = BUZZER_STOPPED; /* Estado actual de la reproducción */

static buzzer_request_t buzzer_request = REQUEST_NONE;

struct gpio_desc *desc_button = NULL;
static int gpio_button_irqn = -1;

struct pwm_device *pwm_device = NULL;
struct pwm_state pwm_state;

static struct music_step default_melody[] = {
    {C4, 4}, {E4, 4}, {G4, 4}, {C5, 4}, {0, 2}, {C5, 4}, {G4, 4}, {E4, 4}, {C4, 4}, {0, 0} // Terminator
};

// Para el exit
static int unloading = 0;

// FIN DE LAS GLOBALES

/* Transform frequency in centiHZ into period in nanoseconds */
static inline unsigned int freq_to_period_ns(unsigned int frequency)
{
  if (frequency == 0)
    return 0;
  else
    return DIV_ROUND_CLOSEST_ULL(100000000000UL, frequency);
}

/* Check if the current step is and end marker */
static inline int is_end_marker(struct music_step *step)
{
  return (step->freq == 0 && step->len == 0);
}

/**
 *  Transform note length into ms,
 * taking the beat of a quarter note as reference
 */
static inline int calculate_delay_ms(unsigned int note_len, unsigned int qnote_ref)
{
  unsigned char duration = (note_len & 0x7f);
  unsigned char triplet = (note_len & 0x80);
  unsigned char i = 0;
  unsigned char current_duration;
  int total = 0;

  /* Calculate the total duration of the note
   * as the summation of the figures that make
   * up this note (bits 0-6)
   */
  while (duration)
  {
    current_duration = (duration) & (1 << i);

    if (current_duration)
    {
      /* Scale note accordingly */
      if (triplet)
        current_duration = (current_duration * 3) / 2;
      /*
       * 24000/qnote_ref denote number of ms associated
       * with a whole note (redonda)
       */
      total += (240000) / (qnote_ref * current_duration);
      /* Clear bit */
      duration &= ~(1 << i);
    }
    i++;
  }
  return total;
}

// Función que toca notas en segundo plano
static void fire_timer(struct timer_list *timer)
{
  unsigned long flags;
  buzzer_state_t estado;

  // Copiamos el estado a una variable local
  spin_lock_irqsave(&sp, flags);
  estado = buzzer_state;
  spin_unlock_irqrestore(&sp, flags);

  if (estado == BUZZER_PLAYING && unloading == 0)
    schedule_work(&work_request);
  return;
}

// Bottom Half
void handle_request(struct work_struct *work)
{
  unsigned long flags;
  buzzer_request_t request;
  buzzer_state_t state;
  int local_beat;

  spin_lock_irqsave(&sp, flags);
  local_beat = beat;

  request = buzzer_request;
  if (request == REQUEST_START)
  {
    next_note = melody;
    buzzer_state = BUZZER_PLAYING;
  }
  else if (request == REQUEST_RESUME)
  {
    buzzer_state = BUZZER_PLAYING;
  }
  else if (request == REQUEST_PAUSE)
  {
    buzzer_state = BUZZER_PAUSED;
  }
  else if (request == REQUEST_CONFIG)
  {
    buzzer_state = BUZZER_STOPPED;
    next_note = melody;
  }

  buzzer_request = REQUEST_NONE;

  state = buzzer_state;
  spin_unlock_irqrestore(&sp, flags);

  if (request == REQUEST_PAUSE)
  {
    del_timer_sync(&timerNota);
    pwm_disable(pwm_device);
  }

  if (state == BUZZER_PLAYING)
  {
    pwm_init_state(pwm_device, &pwm_state);
    pwm_state.period = freq_to_period_ns(next_note->freq);

    pwm_disable(pwm_device);

    if (is_end_marker(next_note))
    {
      spin_lock_irqsave(&sp, flags);
      buzzer_state = BUZZER_STOPPED;
      spin_unlock_irqrestore(&sp, flags);
      printk(KERN_INFO "Buzzer: End of song\n");
      return;
    }

    if (pwm_state.period > 0)
    {
      pwm_set_relative_duty_cycle(&pwm_state, 70, 100);
      pwm_state.enabled = true;
      pwm_apply_state(pwm_device, &pwm_state);
    }
    else
    {
      pwm_disable(pwm_device);
    }

    // Transformamos antes de sumar a jiffies
    mod_timer(&timerNota,
    jiffies + msecs_to_jiffies(
        calculate_delay_ms(next_note->len, local_beat)));

    next_note++;
  }

  return;
}

// Top Half
static irqreturn_t gpio_irq_handler(int irq, void *dev_id)
{
  unsigned long flags;

#ifdef MANUAL_DEBOUNCE
  static unsigned long last_interrupt = 0;
  unsigned long diff = jiffies - last_interrupt;
  if (diff < 20)
    return IRQ_HANDLED;

  last_interrupt = jiffies;
#endif

  // Gestionamos con spin_locks para evitar modificaciones simultaneas
  spin_lock_irqsave(&sp, flags);

  // Si se está cargando una melodía, ignoramos la pulsación
  if (buzzer_request != REQUEST_NONE)
  {
    spin_unlock_irqrestore(&sp, flags);
    return IRQ_HANDLED;
  }

  if (buzzer_state == BUZZER_PLAYING)
    buzzer_request = REQUEST_PAUSE;
  else if (buzzer_state == BUZZER_PAUSED)
    buzzer_request = REQUEST_RESUME;
  else
    buzzer_request = REQUEST_START;
  spin_unlock_irqrestore(&sp, flags);

  schedule_work(&work_request);

  return IRQ_HANDLED;
}

static ssize_t buzzer_write(struct file *filp, const char __user *buf, size_t len, loff_t *off)
{
  char *kbuf;
  struct music_step *new_melody;
  unsigned long flags;
  ssize_t ret = len;
  int num;

  if (len >= PAGE_SIZE)
    return -EINVAL;

  kbuf = vmalloc(PAGE_SIZE);
  if (kbuf == NULL)
    return -ENOMEM;

  // Hacemos copia de los datos introducidos por el usuario
  if (copy_from_user(kbuf, buf, len))
  {
    ret = -EFAULT;
    goto out_kbuf;
  }
  kbuf[len] = '\0';

  if (strncmp(kbuf, "music ", 6) == 0)
  {
    char *ptr = kbuf + 6;
    char *token;
    int pos = 0;

    new_melody = vmalloc(PAGE_SIZE);
    if (new_melody == NULL)
    {
      ret = -ENOMEM;
      goto out_kbuf;
    }

    // Separamos por notas(frecuencia y duracion)
    while ((token = strsep(&ptr, ",")) != NULL)
    {
      char *freq_str = strsep(&token, ":");
      char *len_str = strsep(&token, ":");
      unsigned int freq, duration;

      if (len_str == NULL || token != NULL ||
          kstrtouint(freq_str, 0, &freq) ||
          kstrtouint(len_str, 0, &duration))
      {
        ret = -EINVAL;
        goto out_melody;
      }

      // Miramos que los valores de frecuencia sean validos y que no sean el fin
      if (freq > 0xFFFFFF || duration > 0xFF ||
        (duration & 0x7F) == 0 ||
        pos >= MAX_STEPS - 1)
      {
        ret = -EINVAL;
        goto out_melody;
      }

      new_melody[pos].freq = freq;
      new_melody[pos].len = duration;
      pos++;
    }

    new_melody[pos].freq = 0;
    new_melody[pos].len = 0;

    // Si esta libre reservamos el turno para cambiar la melodia(no hay ningun spin_lock anterior bloqueando)
    spin_lock_irqsave(&sp, flags);
    if (buzzer_state == BUZZER_PLAYING || buzzer_request != REQUEST_NONE)
    {
      spin_unlock_irqrestore(&sp, flags);
      ret = -EBUSY;
      goto out_melody;
    }
    buzzer_request = REQUEST_CONFIG;

    // copiamos la melodia nueva y ponemos en cola
    memcpy(melody, new_melody, (pos + 1) * sizeof(struct music_step));
    schedule_work(&work_request);

    spin_unlock_irqrestore(&sp, flags);

  out_melody:
    vfree(new_melody);
  }
  else if (sscanf(kbuf, "beat %d", &num) == 1)
  {
    if (num <= 0 || num > MAX_BEAT)
    {
      ret = -EINVAL;
    }
    else
    {
      spin_lock_irqsave(&sp, flags);
      beat = num;
      spin_unlock_irqrestore(&sp, flags);
    }
  }
  else
  {
    ret = -EINVAL;
  }

out_kbuf:
  vfree(kbuf);
  return ret;
}

static ssize_t buzzer_read(struct file *filp, char __user *buf, size_t len, loff_t *off)
{
  unsigned long flags;
  char kbuf[128];
  int size;
  int local_beat;
  

  spin_lock_irqsave(&sp, flags);
  local_beat = beat;
  spin_unlock_irqrestore(&sp, flags);

  if (*off > 0)
    return 0;

  size = sprintf(kbuf, "beat=%i\n", local_beat);

  if (size > len)
  {
    return -EINVAL;
  }
  if (copy_to_user(buf, kbuf, size))
  {
    return -EFAULT;
  }

  *off += size;

  return size;
}

static struct file_operations fops = {
    .owner = THIS_MODULE,
    .write = buzzer_write,
    .read = buzzer_read,
};

static struct miscdevice misc_buzzer = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = DEVICE_NAME,
    .mode = 0666,
    .fops = &fops,
};

static int __init buzzer_init(void)
{
  unsigned long flags;
  int err = 0;

  if (!(melody = vmalloc(PAGE_SIZE)))
  {
    return -ENOMEM;
  }

  // Cargamos la melodia por defecto
  memcpy(melody, default_melody, sizeof(default_melody));

  /* Request utilization of PWM0 device */
  pwm_device = pwm_request(0, PWM_DEVICE_NAME);
  if (IS_ERR(pwm_device))
  {
    err = PTR_ERR(pwm_device);
    goto err_melody;
  }

  /* Requesting Button's GPIO */
  err = gpio_request(GPIO_BUTTON, "button");
  if (err)
  {
    pr_err("ERROR: GPIO %d request\n", GPIO_BUTTON);
    goto err_pwm;
  }

  /* Configure Button */
  if (!(desc_button = gpio_to_desc(GPIO_BUTTON)))
  {
    pr_err("GPIO %d is not valid\n", GPIO_BUTTON);
    err = -EINVAL;
    goto err_gpio;
  }

  // configure the BUTTON GPIO as input
  gpiod_direction_input(desc_button);

#ifndef MANUAL_DEBOUNCE
  // Debounce the button with a delay of 200ms
  err = gpiod_set_debounce(desc_button, 200);
  if (err < 0)
  {
    pr_err("ERROR: gpio_set_debounce - %d\n", GPIO_BUTTON);
    goto err_gpio;
  }
#endif

  // Get the IRQ number for our GPIO
  gpio_button_irqn = gpiod_to_irq(desc_button);
  if (gpio_button_irqn < 0)
  {
    err = gpio_button_irqn;
    goto err_gpio;
  }
  pr_info("IRQ Number = %d\n", gpio_button_irqn);

  timer_setup(&timerNota, fire_timer, 0);
  INIT_WORK(&work_request, handle_request);

  err = request_irq(gpio_button_irqn, gpio_irq_handler,
                    IRQF_TRIGGER_RISING, "button_music", NULL);
  if (err)
  {
    pr_err("buzzer: cannot register IRQ\n");
    goto err_gpio;
  }

  // Si todo ha salido bien entonces hacemos el register
  err = misc_register(&misc_buzzer);
  if (err)
  {
    pr_err("buzzer: error at misc register\n");
    goto err_irq;
  }

  return 0;

  // Errores para liberar la memoria correspondiente
err_irq:
  free_irq(gpio_button_irqn, NULL);

  spin_lock_irqsave(&sp, flags);
  unloading = 1;
  spin_unlock_irqrestore(&sp, flags);

  del_timer_sync(&timerNota);
  cancel_work_sync(&work_request);
  del_timer_sync(&timerNota);
  // Apagamos el PWM
  pwm_disable(pwm_device);
err_gpio:
  gpio_free(GPIO_BUTTON);
err_pwm:
  pwm_free(pwm_device);
err_melody:
  vfree(melody);
  return err;
}

// Actualizado
static void __exit buzzer_exit(void)
{
  unsigned long flags;
  // Quitamos /dev/buzzer y la interrupcion del boton
  misc_deregister(&misc_buzzer);
  free_irq(gpio_button_irqn, NULL);

  // Paramos el timer dos veces por si la tarea programa otro timer mientras lo paramos
  spin_lock_irqsave(&sp, flags);
  unloading = 1;  
  spin_unlock_irqrestore(&sp, flags);

  del_timer_sync(&timerNota);
  cancel_work_sync(&work_request);
  del_timer_sync(&timerNota);

  // Apagamos el PWM
  pwm_disable(pwm_device);

  // Liberamos todo
  pwm_free(pwm_device);
  gpio_free(GPIO_BUTTON);
  vfree(melody);

  printk(KERN_INFO "buzzer: Exiting module\n");
}
module_init(buzzer_init);
module_exit(buzzer_exit);