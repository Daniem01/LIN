#include <linux/module.h>
#include <asm-generic/errno.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("timerLeds with time parameter");
MODULE_AUTHOR("Daniel Martin del Castillo y Daniel Manjon Caballero");

#define ALL_LEDS_ON 0x7
#define ALL_LEDS_OFF 0

#define MANUAL_DEBOUNCE

#define NR_GPIO_LEDS  3

const int led_gpio[NR_GPIO_LEDS] = {25, 27, 4};

// timer
int timer_period_ms = 1000;
module_param(timer_period_ms, int, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
MODULE_PARM_DESC(timer_period_ms, "Period time in miliseconds");

struct timer_list timerLeds;

// Running representa si el temporizador está activo
bool running = true;

// Stopping representa que se ha pedido parar el temporizador,
// pero la tarea diferida no ha acabado todavía, así que las pulsaciones
// al botón están deshabilitadas
bool stopping = false;

// cerrojo para protejer running y stopping en el irq handler
DEFINE_SPINLOCK(sp);

struct work_struct work_postponed;

/* Array to hold gpio descriptors */
struct gpio_desc* gpio_descriptors[NR_GPIO_LEDS];

#define GPIO_BUTTON 22
struct gpio_desc* desc_button = NULL;
static int gpio_button_irqn = -1;
static int led_state = ALL_LEDS_OFF;

/* Set led state to that specified by mask */
static inline int set_pi_leds(unsigned int mask) {
  int i;
  for (i = 0; i < NR_GPIO_LEDS; i++)
    gpiod_set_value(gpio_descriptors[i], (mask >> i) & 0x1 );
  return 0;
}

// Bottom Half (del_timer_sync() es bloqueante y no puede usarse en contexto de Interrupción)
void smp_safe_timer_del(struct work_struct *work){
    unsigned long flags;  
  
    del_timer_sync(&timerLeds);

    spin_lock_irqsave(&sp,flags);
    stopping = false;
    spin_unlock_irqrestore(&sp,flags);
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

  //Procesamiento de la interrupción:

  spin_lock_irqsave(&sp,flags);

  if(stopping){
    spin_unlock_irqrestore(&sp,flags);
    return IRQ_HANDLED;
  }

  if(running){
    
    running = false;
    stopping = true;
    schedule_work(&work_postponed);

    printk(KERN_INFO "timerLeds: timer Stopped\n"); 

  }
  else{
    
    running = true;
    timerLeds.expires = jiffies + ((HZ*timer_period_ms)/1000); 
    add_timer(&timerLeds);

    printk(KERN_INFO "timerLeds: timer reactivated\n");

  }

  spin_unlock_irqrestore(&sp,flags);

  return IRQ_HANDLED;
}

/* Function invoked when timer expires (fires) */
static void fire_timer(struct timer_list *timer)
{

    unsigned long flags;

    spin_lock_irqsave(&sp,flags);

    if(!running){
        spin_unlock_irqrestore(&sp,flags);
        return;
    }

    if(led_state == ALL_LEDS_ON)led_state = ALL_LEDS_OFF;
    else led_state++;

    set_pi_leds(led_state);

    /* Re-activate the timer one second from now */
    mod_timer(timer, jiffies + ((HZ*timer_period_ms)/1000));

    spin_unlock_irqrestore(&sp,flags);
}

static int __init timerLeds_init(void)
{
  int i, j;
  int err = 0;
  char gpio_str[10];
  unsigned char gpio_out_ok = 0;

  // TIMER:

  if(timer_period_ms <= 0){
    printk(KERN_INFO "timerLeds: param 'timer_period_ms' has invalid value (%i), returning to value 1000ms...\n",timer_period_ms);
    timer_period_ms = 1000;
  }

    // GPIO:

  for (i = 0; i < NR_GPIO_LEDS; i++) {
    /* Build string ID */
    sprintf(gpio_str, "led_%d", i);
    //Requesting the GPIO
    if ((err = gpio_request(led_gpio[i], gpio_str))) {
      pr_err("Failed GPIO[%d] %d request\n", i, led_gpio[i]);
      goto err_handle;
    }

    /* Transforming into descriptor **/
    if (!(gpio_descriptors[i] = gpio_to_desc(led_gpio[i]))) {
      pr_err("GPIO[%d] %d is not valid\n", i, led_gpio[i]);
      err = -EINVAL;
      goto err_handle;
    }

    gpiod_direction_output(gpio_descriptors[i], 0);
  }


  /* Requesting Button's GPIO */
  if ((err = gpio_request(GPIO_BUTTON, "button"))) {
    pr_err("ERROR: GPIO %d request\n", GPIO_BUTTON);
    goto err_handle;
  }

  /* Configure Button */
  if (!(desc_button = gpio_to_desc(GPIO_BUTTON))) {
    pr_err("GPIO %d is not valid\n", GPIO_BUTTON);
    err = -EINVAL;
    goto err_handle;
  }

  gpio_out_ok = 1;

  //configure the BUTTON GPIO as input
  gpiod_direction_input(desc_button);

  /*
  ** The lines below are commented because gpiod_set_debounce is not supported
  ** in the Raspberry pi. Debounce is handled manually in this driver.
  */
#ifndef MANUAL_DEBOUNCE
  //Debounce the button with a delay of 200ms
  if (gpiod_set_debounce(desc_button, 200) < 0) {
    pr_err("ERROR: gpio_set_debounce - %d\n", GPIO_BUTTON);
    goto err_handle;
  }
#endif

  //Get the IRQ number for our GPIO
  gpio_button_irqn = gpiod_to_irq(desc_button);
  pr_info("IRQ Number = %d\n", gpio_button_irqn);

  set_pi_leds(ALL_LEDS_OFF);

  timer_setup(&timerLeds, fire_timer, 0);
  timerLeds.expires = jiffies + ((HZ*timer_period_ms)/1000); 
  add_timer(&timerLeds);

  INIT_WORK(&work_postponed, smp_safe_timer_del);

  if (request_irq(gpio_button_irqn,             //IRQ number
                  gpio_irq_handler,   //IRQ handler
                  IRQF_TRIGGER_RISING,        //Handler will be called in raising edge
                  "button_leds",               //used to identify the device name using this IRQ
                  NULL)) {                    //device id for shared IRQ
    pr_err("my_device: cannot register IRQ ");
    goto err_handle;
  }

  return 0;
err_handle:
  for (j = 0; j < i; j++)
    gpio_free(led_gpio[j]);

  if (gpio_out_ok)
    gpio_free(GPIO_BUTTON);

  return err;
}

static void __exit timerLeds_exit(void) {
    int i;
    unsigned long flags;

    free_irq(gpio_button_irqn, NULL);

    spin_lock_irqsave(&sp, flags);
    running = false;
    spin_unlock_irqrestore(&sp, flags);

    flush_work(&work_postponed);
    del_timer_sync(&timerLeds);

    set_pi_leds(ALL_LEDS_OFF);

    // Liberar GPIOs
    for (i = 0; i < NR_GPIO_LEDS; i++)
        gpio_free(led_gpio[i]);

    gpio_free(GPIO_BUTTON);

    printk(KERN_INFO "timerLeds: Exiting module. Goodbye\n");
}

module_init(timerLeds_init);
module_exit(timerLeds_exit);