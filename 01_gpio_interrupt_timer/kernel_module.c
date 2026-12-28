#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/interrupt.h>
#include <linux/gpio.h>
#include <linux/spinlock.h>
#include <linux/timer.h>

#define HIGH 1
#define LOW 0

#define STOP       0
#define BLINK_ALL  1
#define SHIFT      2
#define MANUAL     3

// 핀 설정
int led[4] = { 23, 24, 25, 1 };
int sw[4] = { 4, 17, 27, 22 };
int sw_irq[4];
static int manual_state[4] = { 0, 0, 0, 0 };

// 디바운싱 변수
static unsigned long last_irq_time = 0;

// 타이머 및 상태 전역 변수
static struct timer_list timer;
static DEFINE_SPINLOCK(state_lock);
static int mode = STOP;
static int flag = 0;
static int idx = 0;

// state_lock을 잡은 상태에서 모드, LED, 타이머를 함께 갱신
static void update_mode(int new_mode) {
    int i;
    mode = new_mode;
    del_timer(&timer);
	// STOP, MANUAL이면 끄기
    for (i = 0; i < 4; i++) {
        gpio_set_value(led[i], LOW);
        if (mode == STOP || mode == MANUAL) {
         	manual_state[i] = 0;
        }
    }

    flag = 0;
    idx = 0;
	// BLINK ALL, SHIFT면 켜기
    if (mode == BLINK_ALL || mode == SHIFT) {
        mod_timer(&timer, jiffies + HZ * 2);
    }
}

static void stop_timer(void) {
    unsigned long flags;

    spin_lock_irqsave(&state_lock, flags);
    update_mode(STOP);
    spin_unlock_irqrestore(&state_lock, flags);
    del_timer_sync(&timer);
}

// 타이머 콜백
static void timer_cb(struct timer_list* timer) {
    unsigned long flags;
    int i;

    spin_lock_irqsave(&state_lock, flags);
    // 실행 중 모드가 바뀌어 다시 예약된 경우 이번 콜백은 건너뜀
    if (timer_pending(timer))
        goto out;

	// 전체모드
    if (mode == BLINK_ALL) {
        flag = !flag;
        for (i = 0; i < 4; i++) {
            gpio_set_value(led[i], flag);
        }
    }
    // 개별모드
    else if (mode == SHIFT) {
        for (i = 0; i < 4; i++) {
            gpio_set_value(led[i], LOW);
        }
        gpio_set_value(led[idx], HIGH);

        idx++;
        if (idx >= 4) idx = 0;
    }

    if (mode == BLINK_ALL || mode == SHIFT) {
        mod_timer(timer, jiffies + HZ * 2);
    }
out:
    spin_unlock_irqrestore(&state_lock, flags);
}

// 스위치 인터럽트 핸들러
irqreturn_t irq_handler(int irq, void* dev_id) {
    unsigned long flags;

    spin_lock_irqsave(&state_lock, flags);
    // 디바운싱 조건문
    if (jiffies - last_irq_time < msecs_to_jiffies(200)) {
        goto out;
    }
    last_irq_time = jiffies;
    
  	// 수동모드일 때
    if (mode == MANUAL) {
        int target = -1;
        if (irq == sw_irq[0]) target = 0;
        else if (irq == sw_irq[1]) target = 1;
        else if (irq == sw_irq[2]) target = 2;
        else if (irq == sw_irq[3]) {
            update_mode(STOP);
            goto out;
        }

        if (target != -1) {
            manual_state[target] = !manual_state[target];
            gpio_set_value(led[target], manual_state[target]);
        }
    }
    // 수동모드 아닐때
    else {
        if (irq == sw_irq[0]) {
            update_mode(BLINK_ALL);
        }
        else if (irq == sw_irq[1]) {
            update_mode(SHIFT);
        }
        else if (irq == sw_irq[2]) {
            update_mode(MANUAL);
        }
        else if (irq == sw_irq[3]) {
            update_mode(STOP);
        }
    }
out:
    spin_unlock_irqrestore(&state_lock, flags);
    return IRQ_HANDLED;
}

static int assign1_init(void) {
    int res, i;
    int led_count = 0;
    int sw_count = 0;
    int irq_count = 0;

    printk(KERN_INFO "Assign1 Init!\n");
    
    // 타이머 초기화
    timer_setup(&timer, timer_cb, 0);

    // LED GPIO 요청 및 초기화
    for (i = 0; i < 4; i++) {
        res = gpio_request(led[i], "LED");
        if (res < 0) {
            printk(KERN_ERR "assign1: LED gpio_request failed: %d\n", res);
            goto err_resources;
        }
        led_count++;

        if (gpio_cansleep(led[i])) {
            res = -EOPNOTSUPP;
            printk(KERN_ERR "assign1: LED GPIO %d can sleep\n", led[i]);
            goto err_resources;
        }
        res = gpio_direction_output(led[i], LOW); // 초기 상태 OFF
        if (res < 0) {
            printk(KERN_ERR "assign1: LED direction failed: %d\n", res);
            goto err_resources;
        }
    }

    // IRQ 등록 전에 모든 Switch GPIO와 IRQ 번호를 준비
    for(i = 0; i < 4; i++) {
        res = gpio_request(sw[i], "SW");
        if (res < 0) {
            printk(KERN_ERR "assign1: switch gpio_request failed: %d\n", res);
            goto err_resources;
        }
        sw_count++;

        res = gpio_direction_input(sw[i]);
        if (res < 0) {
            printk(KERN_ERR "assign1: switch direction failed: %d\n", res);
            goto err_resources;
        }
        sw_irq[i] = gpio_to_irq(sw[i]);
        if (sw_irq[i] < 0) {
            res = sw_irq[i];
            printk(KERN_ERR "assign1: gpio_to_irq failed: %d\n", res);
            goto err_resources;
        }
    }

    for (i = 0; i < 4; i++) {
        res = request_irq(sw_irq[i], (irq_handler_t)irq_handler,
            IRQF_TRIGGER_RISING, "SW_IRQ", &sw[i]);

        if (res < 0) {
            printk(KERN_ERR "assign1: IRQ request failed: %d\n", res);
            goto err_resources;
        }
        irq_count++;
    }

    return 0;

err_resources:
    if (irq_count > 0) {
        while (irq_count > 0) {
            irq_count--;
            free_irq(sw_irq[irq_count], &sw[irq_count]);
        }
        stop_timer();
    }
    while (sw_count > 0)
        gpio_free(sw[--sw_count]);
    while (led_count > 0)
        gpio_free(led[--led_count]);
    return res;
}

static void assign1_exit(void) {
    int i;
    printk(KERN_INFO "Assign1 Exit!\n");
    // 새 타이머 동작이 시작되지 않도록 IRQ를 먼저 해제
    for (i = 0; i < 4; i++)
        free_irq(sw_irq[i], &sw[i]);

    stop_timer();

    // LED GPIO 해제
    for (i = 0; i < 4; i++)
        gpio_free(led[i]);
    // Switch GPIO 해제
    for (i = 0; i < 4; i++)
        gpio_free(sw[i]);
}

module_init(assign1_init);
module_exit(assign1_exit);
MODULE_LICENSE("GPL");
