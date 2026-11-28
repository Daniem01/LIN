#include <linux/module.h>
#include <asm-generic/errno.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <asm-generic/errno.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/pwm.h>
#include <linux/miscdevice.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <linux/timer.h>
#include <linux/spinlock.h>
#include <linux/gpio/consumer.h>
#include <linux/math.h>
#include <linux/mm.h>

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("buzzer para práctica 5 Parte B");
MODULE_AUTHOR("Daniel Martin del Castillo y Daniel Manjon Caballero");

#define DEVICE_NAME "Buzzer"
#define PWM_DEVICE_NAME "pwmchip0"
#define GPIO_BUTTON 22

#define MANUAL_DEBOUNCE

struct music_step {
	unsigned int freq: 24; /* Frequency in centihertz */
	unsigned int len: 8;	 /* Duration of the note */
};

typedef enum {
    BUZZER_STOPPED, /* Buzzer no reproduce nada (la melodía terminó o no ha comenzado) */
    BUZZER_PAUSED,	/* Reproducción pausada por el usuario */
    BUZZER_PLAYING	/* Buzzer reproduce actualmente la melodía */
} buzzer_state_t;

typedef enum {
    REQUEST_START,		/* Usuario pulsó SW1 durante estado BUZZER_STOPPED */
    REQUEST_RESUME,		/* Usuario pulsó SW1 durante estado BUZZER_PAUSED */
    REQUEST_PAUSE,		/* Usuario pulsó SW1 durante estado BUZZER_PLAYING */
    REQUEST_CONFIG,		/* Usuario está configurando actualmente una nueva melodía vía /dev/buzzer  */
    REQUEST_NONE			/* Indicador de petición ya gestionada (a establecer por tarea diferida) */
} buzzer_request_t;

// timer
int timer_period_ms = 1000;
module_param(timer_period_ms, int, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH);
MODULE_PARM_DESC(timer_period_ms, "Period time in miliseconds");

struct timer_list timerLeds;

// Running representa si el temporizador está activo
bool running = false;

// Stopping representa que se ha pedido parar el temporizador,
// pero la tarea diferida no ha acabado todavía, así que las pulsaciones
// al botón están deshabilitadas
bool stopping = false;

// cerrojo para protejer running y stopping en el irq handler
DEFINE_SPINLOCK(sp);

struct work_struct work_postponed;

struct music_step melody*;

static struct music_step* next_note=NULL; /* Puntero a la siguiente nota de la melodía 
											actual  (solo alterado por tarea diferida) */

static buzzer_state_t buzzer_state=BUZZER_STOPPED; /* Estado actual de la reproducción */

static buzzer_request_t buzzer_request=REQUEST_NONE;

struct gpio_desc* desc_button = NULL;
static int gpio_button_irqn = -1;

struct pwm_device *my_pwm_device = NULL;
struct pwm_state my_pwm_state;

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
	while (duration) {
		current_duration = (duration) & (1 << i);

		if (current_duration) {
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

/* Function invoked when timer expires (fires) */
static void fire_timer(struct timer_list *timer)
{

    unsigned long flags;

    spin_lock_irqsave(&sp,flags);

    if(!running){
        spin_unlock_irqrestore(&sp,flags);
        return;
    }

    /*
        HACER COSAS DE MÚSICA
    */

    /* Re-activate the timer one second from now */
    mod_timer(timer, jiffies + ((HZ*timer_period_ms)/1000));

    spin_unlock_irqrestore(&sp,flags);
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

    printk(KERN_INFO "buzzer: song Stopped\n"); 

  }
  else{

    running = true;
    timerLeds.expires = jiffies + ((HZ*timer_period_ms)/1000); 
    add_timer(&timerLeds);

    printk(KERN_INFO "buzzer: song activated\n");

  }

  spin_unlock_irqrestore(&sp,flags);

  return IRQ_HANDLED;
}

static ssize_t buzzer_write(struct file *filp, const char __user *buf, size_t len, loff_t *off){

  // escribir una única vez
  if((*off) > 0){ 
    return 0;
  }

  char kbuf[PAGE_SIZE];

  if(copy_to_user(&kbuf,buf,len))return -EFAULT;

  kbuf[len] = '\0';



  return 0;
}

static struct file_operations fops = {
    .write = buzzer_write,
};

static struct miscdevice misc_buzzer = {
    .minor = MISC_DYNAMIC_MINOR,    
    .name = DEVICE_NAME, 
    .mode = 0666,   
    .fops = &fops,    
};

static int __init buzzer_init(void)
{
  int i, j;
  int err = 0;
  unsigned char gpio_out_ok = 0;

  if(err = misc_register(&misc_prodCons)){
    printk(KERN_INFO "Buzzer: Error at misc register\n");
    return err;
  }

    	/* Request utilization of PWM0 device */
	pwm_device = pwm_request(0, PWM_DEVICE_NAME);

	if (IS_ERR(pwm_device))return PTR_ERR(pwm_device);

  // TO-DO QUITAR: 
  if(timer_period_ms <= 0){
    printk(KERN_INFO "timerLeds: param 'timer_period_ms' has invalid value (%i), returning to value 1000ms...\n",timer_period_ms);
    timer_period_ms = 1000;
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

  INIT_WORK(&work_postponed, smp_safe_timer_del);

  if (request_irq(gpio_button_irqn,             //IRQ number
                  gpio_irq_handler,   //IRQ handler
                  IRQF_TRIGGER_RISING,        //Handler will be called in raising edge
                  "button_music",               //used to identify the device name using this IRQ
                  NULL)) {                    //device id for shared IRQ
    pr_err("my_device: cannot register IRQ ");
    goto err_handle;
  }

  return 0;
err_handle:

  pwm_free(pwm_device);

  if (gpio_out_ok)
    gpio_free(GPIO_BUTTON);

  return err;
}

static void __exit buzzer_exit(void) {
    int i;
    unsigned long flags;

    free_irq(gpio_button_irqn, NULL);

    spin_lock_irqsave(&sp, flags);
    running = false;
    spin_unlock_irqrestore(&sp, flags);

    flush_work(&work_postponed);
    del_timer_sync(&timerLeds);

    gpio_free(GPIO_BUTTON);

    printk(KERN_INFO "buzzer: Exiting module. Goodbye\n");
}

module_init(buzzer_init);
module_exit(buzzer_exit);