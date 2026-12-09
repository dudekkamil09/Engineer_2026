#include <stdio.h>
#include <sys/random.h>
#include <string.h>
#include <inttypes.h>
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "freertos/task.h"

//Tickrate 100Hz

static i2c_master_dev_handle_t lcd;
enum PROGRAM_STATES {MENU, LEDS, SOUND, MIXED};
int program_state = MENU;
int test_count = 1;
volatile gpio_num_t potential_button_clicked = GPIO_NUM_NC;
volatile gpio_num_t button_clicked = GPIO_NUM_NC;
volatile uint64_t potential_time_button_clicked = 0;
volatile uint64_t time_button_clicked = 0;

static TaskHandle_t wait_for_button_task = NULL;
static TimerHandle_t debounce_timer = NULL;
static portMUX_TYPE btn_spinlock = portMUX_INITIALIZER_UNLOCKED;

#define RS (1 << 0)
#define EN (1 << 2)
#define BL (1 << 3)
#define GPIO_CHANGE_MODE_BUTTON 18
#define GPIO_SELECT_MODE_BUTTON 17
#define GPIO_LED_LEFT_HAND 42
#define GPIO_LED_LEFT_FOOT 41
#define GPIO_LED_RIGHT_FOOT 40
#define GPIO_LED_RIGHT_HAND 39
#define GPIO_BUTTON_LEFT_HAND 38
#define GPIO_BUTTON_LEFT_FOOT 37
#define GPIO_BUTTON_RIGHT_FOOT 36
#define GPIO_BUTTON_RIGHT_HAND 35
#define GPIO_BUZZER 7

#define GPIO_ENABLE_LEFT_HAND 13
#define GPIO_ENABLE_LEFT_FOOT 12
#define GPIO_ENABLE_RIGHT_FOOT 11
#define GPIO_ENABLE_RIGHT_HAND 10

static gpio_num_t buttons_gpoi[] = {
    GPIO_BUTTON_RIGHT_HAND,
    GPIO_BUTTON_RIGHT_FOOT,
    GPIO_BUTTON_LEFT_FOOT,
    GPIO_BUTTON_LEFT_HAND
};

static gpio_num_t buttons_enable_gpoi[] = {
    GPIO_ENABLE_RIGHT_HAND,
    GPIO_ENABLE_RIGHT_FOOT,
    GPIO_ENABLE_LEFT_FOOT,
    GPIO_ENABLE_LEFT_HAND
};

static void debounce_timer_cb(TimerHandle_t xTimer) {
    portENTER_CRITICAL(&btn_spinlock);
    uint64_t pt = potential_time_button_clicked;
    gpio_num_t pb = potential_button_clicked;
    potential_button_clicked = GPIO_NUM_NC;
    potential_time_button_clicked = 0;

    if(pb==GPIO_NUM_NC || gpio_get_level(pb)==1) {
        portEXIT_CRITICAL(&btn_spinlock);
        return;
    }
    button_clicked = pb;
    time_button_clicked = pt;
    TaskHandle_t task = wait_for_button_task;
    portEXIT_CRITICAL(&btn_spinlock);
    if (task != NULL) {
        xTaskNotifyGive(task);
    }
}

static void IRAM_ATTR button_interrupt(void *arg) {
    portENTER_CRITICAL_ISR(&btn_spinlock);
    uint64_t time = esp_timer_get_time();
    gpio_num_t button = (gpio_num_t)(intptr_t)arg;

    if((time - potential_time_button_clicked) < 20000) {
        portEXIT_CRITICAL_ISR(&btn_spinlock);
        return;
    }

    potential_time_button_clicked = time;
    potential_button_clicked = button;

    portEXIT_CRITICAL_ISR(&btn_spinlock);
    BaseType_t high_task_awoken = pdFALSE;
    xTimerResetFromISR(debounce_timer, &high_task_awoken);
    portYIELD_FROM_ISR(high_task_awoken);
}

static void pcf_write(uint8_t v) {
    uint8_t b = v | BL;
    i2c_master_transmit(lcd, &b, 1, 100);
}

//Send data with EN on falling edge so the LCD reads the data
static void pulse_en(uint8_t v) {
    pcf_write(v | EN);
    esp_rom_delay_us(1);
    pcf_write(v & ~EN);
    esp_rom_delay_us(50);
}

static void send_byte(uint8_t val, bool data) {
    uint8_t rs = data ? RS : 0;
    pulse_en((val & 0xF0) | rs);
    pulse_en(((val << 4) & 0xF0) | rs);
}

//Initialize LCD connection and set 4-bit mode
void init_lcd() {
    vTaskDelay(pdMS_TO_TICKS(60));
    pulse_en(0x30);
    vTaskDelay(pdMS_TO_TICKS(10));
    pulse_en(0x30);
    esp_rom_delay_us(150);
    pulse_en(0x30);
    esp_rom_delay_us(150);
    pulse_en(0x20);
    esp_rom_delay_us(150);

    send_byte(0x28, false);
    send_byte(0x0C, false);
    send_byte(0x01, false);
    vTaskDelay(pdMS_TO_TICKS(10));
    send_byte(0x06, false);
}

//Use loop to send text to lcd line and clear remaining characters with spaces
void lcd_write_line(char *text) {
    int missing_length = (strlen(text) < 16) ? 16-strlen(text) : 0;
    for (const char *s = text; *s; s++) send_byte((uint8_t)*s, true);
    for (size_t i=0; i<missing_length; i++) send_byte(' ', true);
}

//Init all used gpios
void init_gpios() {
    static const int button_pins[] = {
        GPIO_CHANGE_MODE_BUTTON,
        GPIO_SELECT_MODE_BUTTON,
        GPIO_BUTTON_LEFT_HAND,
        GPIO_BUTTON_RIGHT_HAND,
        GPIO_BUTTON_LEFT_FOOT,
        GPIO_BUTTON_RIGHT_FOOT,
        GPIO_ENABLE_RIGHT_FOOT,
        GPIO_ENABLE_LEFT_FOOT,
        GPIO_ENABLE_RIGHT_HAND,
        GPIO_ENABLE_LEFT_HAND
    };

    static const int output_pins[] = {
        GPIO_LED_LEFT_HAND,
        GPIO_LED_RIGHT_HAND,
        GPIO_LED_LEFT_FOOT,
        GPIO_LED_RIGHT_FOOT,
        GPIO_BUZZER
    };

    size_t button_count = sizeof(button_pins) / sizeof(button_pins[0]);
    size_t output_pins_count = sizeof(output_pins) / sizeof(output_pins[0]);

    for (size_t i = 0; i < button_count; i++) {
        gpio_set_direction((gpio_num_t)button_pins[i], GPIO_MODE_INPUT);
        gpio_set_pull_mode((gpio_num_t)button_pins[i], GPIO_PULLUP_ONLY);
    }
    
    for (size_t i = 0; i < output_pins_count; i++) {
        gpio_set_direction((gpio_num_t)output_pins[i], GPIO_MODE_OUTPUT);
        gpio_set_pull_mode((gpio_num_t)output_pins[i], GPIO_PULLUP_DISABLE);
        gpio_set_level((gpio_num_t)output_pins[i], 0);
    }
}

//Wait for one of the inputs passed in array and return input which is detected
int wait_for_input(int inputs[], size_t count) {
    if (inputs == NULL || count == 0) {
        return 0;
    }

    while(1){
        for(size_t i=0; i<count; i++) {
            int input = (gpio_num_t)inputs[i];
            if(gpio_get_level(input) == 0) {
                vTaskDelay(pdMS_TO_TICKS(20));
                if(gpio_get_level(input) == 0) {
                    return input;
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

//Waits until the button is released to avoid repeated triggers
void wait_for_button_release(int button_id) {
    gpio_num_t button = (gpio_num_t)button_id;
    while(1) {
        if(gpio_get_level(button) == 1) {
            vTaskDelay(pdMS_TO_TICKS(20));
            if(gpio_get_level(button) == 1) {
                return;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

void select_test_count() {
    while(true) {
        send_byte(0x80 | 0x00, false); //Set cursor position to 00
        lcd_write_line("Wybierz ilosc:");
        
        char count[3];
        snprintf(count, sizeof(count), "%02d", test_count);
        send_byte(0x80 | 0x40, false); //Set cursor position to 00
        lcd_write_line(count);

        int button_id = wait_for_input((int[]){GPIO_CHANGE_MODE_BUTTON,GPIO_SELECT_MODE_BUTTON}, 2);
        switch (button_id){
            case GPIO_CHANGE_MODE_BUTTON:
                test_count = (test_count+1)%11;
                if(test_count == 0) {test_count++;}
                wait_for_button_release(button_id);
                break;
            case GPIO_SELECT_MODE_BUTTON:
                wait_for_button_release(button_id);
                return;
        }
    }
}

//Main menu which allows to choose test mode
void menu_mode() {
    char *mode[] = {"Wizualny", "Akustyczny", "Mieszany"};
    int mode_id = 0;

    send_byte(0x80 | 0x00, false); //Set cursor position to 00
    lcd_write_line("Wybierz tryb:");

    while(true) {
        send_byte(0x80 | 0x40, false); //Set cursor to next line
        lcd_write_line(mode[mode_id]);

        int button_id = wait_for_input((int[]){GPIO_CHANGE_MODE_BUTTON,GPIO_SELECT_MODE_BUTTON}, 2);
        switch (button_id){
            case GPIO_CHANGE_MODE_BUTTON:
                mode_id = (mode_id+1)%3;
                wait_for_button_release(button_id);
                break;
            case GPIO_SELECT_MODE_BUTTON:
                wait_for_button_release(button_id);
                select_test_count();
                program_state = mode_id+1;
                return;
        }
    }
}

//Return random uint32_t from range
uint32_t get_random_uint32(uint32_t min, uint32_t max) {
    uint32_t random = 0;
    uint32_t span = max-min+1;
    getrandom(&random, sizeof(random), 0);
    random = (random%span)+min;
    return random;
}

gpio_num_t get_random_button_id() {
    uint8_t i=0;
    gpio_num_t buttons[] = {GPIO_NUM_NC, GPIO_NUM_NC, GPIO_NUM_NC, GPIO_NUM_NC};
    for(size_t u=0;u<4;u++) {
        if(gpio_get_level(buttons_enable_gpoi[u])==0) {
            buttons[i] = buttons_enable_gpoi[u];
            i++;
        }
    }

    if(i==0) {
        return GPIO_NUM_NC;
    }

    uint8_t random = get_random_uint32(0,(i-1));
    return (buttons[random]+25);
}

void turn_off_leds() {
    gpio_set_level(GPIO_LED_LEFT_HAND, 0);
    gpio_set_level(GPIO_LED_LEFT_FOOT, 0);
    gpio_set_level(GPIO_LED_RIGHT_FOOT, 0);
    gpio_set_level(GPIO_LED_RIGHT_HAND, 0);
}

void buttons_interraupts_enable() {
    button_clicked = GPIO_NUM_NC;
    time_button_clicked = 0;
    wait_for_button_task = xTaskGetCurrentTaskHandle();
    for(size_t i=0;i<4;i++) {
        gpio_set_intr_type(buttons_gpoi[i], GPIO_INTR_NEGEDGE);
        gpio_isr_handler_add(buttons_gpoi[i], button_interrupt, (void *)(intptr_t)buttons_gpoi[i]);
    }
}

void buttons_interrupts_disable() {
    for(size_t i=0;i<4;i++) {
        gpio_isr_handler_remove(buttons_gpoi[i]);
    }
    xTimerStop(debounce_timer, 0);
    portENTER_CRITICAL(&btn_spinlock);
    potential_button_clicked = GPIO_NUM_NC;
    potential_time_button_clicked = 0;
    portEXIT_CRITICAL(&btn_spinlock);
}

void time_to_sting(uint64_t time, char *text, size_t size_of_text){
    uint64_t seconds = time / 1000000ULL;
    uint64_t millis  = (time % 1000000ULL) / 1000ULL;

    snprintf(text, size_of_text, "%" PRIu64 ".%03" PRIu64 " s", seconds, millis);
}

void print_falstart() {
    send_byte(0x80 | 0x00, false); //Set cursor position to first line
    lcd_write_line("Falstart");
    buttons_interrupts_disable();
    vTaskDelay(pdMS_TO_TICKS(2000));
}

void leds_mode() {
    uint64_t total_time = 0;
    uint64_t counter = 0;

    for(int i=0;i<test_count;i++) {
        send_byte(0x80 | 0x00, false); //Set cursor position to first line
        lcd_write_line("................");

        send_byte(0x80 | 0x40, false); //Set cursor position to second line
        lcd_write_line("");
        
        ulTaskNotifyTake(pdTRUE, 0);
        uint32_t random = get_random_uint32(2000, 6000);
        gpio_num_t button_id = get_random_button_id();

        if(button_id == GPIO_NUM_NC) {
            program_state = MENU;
            return;
        }

        buttons_interraupts_enable();
        vTaskDelay(pdMS_TO_TICKS(random));
        

        if(button_clicked != GPIO_NUM_NC) {
            print_falstart();
            continue;
        }

        turn_off_leds();
        uint64_t led_time = esp_timer_get_time();
        gpio_set_level(button_id+4, 1);

        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);//Wait for interrupt signal
        buttons_interrupts_disable();
        turn_off_leds();

        if(time_button_clicked<=led_time) {
            print_falstart();
            continue;
        }
        uint64_t final_time = time_button_clicked-led_time;


        if(button_id != button_clicked) {
            send_byte(0x80 | 0x00, false); //Set cursor position to first line
            lcd_write_line("Nieprawidlowy");

            send_byte(0x80 | 0x40, false); //Set cursor position to second line
            lcd_write_line("Przycisk");
            
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        //Cancel if reactiontime is faster than medically possible
        if (final_time < 100000) {
            print_falstart();
            continue;
        }

        send_byte(0x80 | 0x00, false); //Set cursor position to first line
        lcd_write_line("Czas reakcji:");

        char final_time_char[17];
        time_to_sting(final_time,final_time_char, sizeof(final_time_char));
        send_byte(0x80 | 0x40, false); //Set cursor position to second line
        lcd_write_line(final_time_char);
        total_time += final_time;
        counter++;

        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    send_byte(0x80 | 0x00, false); //Set cursor position to first line

    if(counter>0) {
        lcd_write_line("Sredni czas:");
        total_time = total_time/counter;
        char final_time_char[17];
        time_to_sting(total_time,final_time_char, sizeof(final_time_char));
        send_byte(0x80 | 0x40, false); //Set cursor position to second line
        lcd_write_line(final_time_char);
    } else {
        lcd_write_line("Poprawne");
        send_byte(0x80 | 0x40, false); //Set cursor position to second line
        lcd_write_line("Wykonania: 0");
    }

    vTaskDelay(pdMS_TO_TICKS(4000));
    program_state = MENU;
}

void sound_mode() {
    uint64_t total_time = 0;
    uint64_t counter = 0;

    for(int i=0;i<test_count;i++) {
        send_byte(0x80 | 0x00, false); //Set cursor position to first line
        lcd_write_line("................");

        send_byte(0x80 | 0x40, false); //Set cursor position to second line
        lcd_write_line("");
        
        ulTaskNotifyTake(pdTRUE, 0);
        uint32_t random = get_random_uint32(2000, 6000);

        buttons_interraupts_enable();
        vTaskDelay(pdMS_TO_TICKS(random));
        
        if(button_clicked != GPIO_NUM_NC) {
            print_falstart();
            continue;
        }
        
        uint64_t sound_time = esp_timer_get_time();
        gpio_set_level(GPIO_BUZZER, 1);
        vTaskDelay(pdMS_TO_TICKS(100));
        gpio_set_level(GPIO_BUZZER, 0);

        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);//Wait for interrupt signal
        buttons_interrupts_disable();

        if(time_button_clicked<=sound_time) {
            print_falstart();
            continue;
        }
        uint64_t final_time = time_button_clicked-sound_time;

        //Cancel if reactiontime is faster than medically possible
        if (final_time < 100000) {
            print_falstart();
            continue;
        }

        send_byte(0x80 | 0x00, false); //Set cursor position to first line
        lcd_write_line("Czas reakcji:");

        char final_time_char[17];
        time_to_sting(final_time,final_time_char, sizeof(final_time_char));
        send_byte(0x80 | 0x40, false); //Set cursor position to second line
        lcd_write_line(final_time_char);
        total_time += final_time;
        counter++;

        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    send_byte(0x80 | 0x00, false); //Set cursor position to first line

    if(counter>0) {
        lcd_write_line("Sredni czas:");
        total_time = total_time/counter;
        char final_time_char[17];
        time_to_sting(total_time,final_time_char, sizeof(final_time_char));
        send_byte(0x80 | 0x40, false); //Set cursor position to second line
        lcd_write_line(final_time_char);
    } else {
        lcd_write_line("Poprawne");
        send_byte(0x80 | 0x40, false); //Set cursor position to second line
        lcd_write_line("Wykonania: 0");
    }

    vTaskDelay(pdMS_TO_TICKS(4000));
    program_state = MENU;
}

void mixed_mode() {
    uint64_t total_time = 0;
    uint64_t counter = 0;

    for(int i=0;i<test_count;i++) {
        send_byte(0x80 | 0x00, false); //Set cursor position to first line
        lcd_write_line("................");

        send_byte(0x80 | 0x40, false); //Set cursor position to second line
        lcd_write_line("");

        //get test mode
        uint32_t mode = get_random_uint32(0,1);
        
        ulTaskNotifyTake(pdTRUE, 0);
        uint32_t random = get_random_uint32(2000, 6000);
        gpio_num_t button_id = get_random_button_id();

        if(button_id == GPIO_NUM_NC) {
            program_state = MENU;
            return;
        }

        buttons_interraupts_enable();
        vTaskDelay(pdMS_TO_TICKS(random));
        

        if(button_clicked != GPIO_NUM_NC) {
            print_falstart();
            continue;
        }

        turn_off_leds();
        uint64_t test_time = esp_timer_get_time();
        if(mode==0) {
            gpio_set_level(button_id+4, 1);
        } else {
            gpio_set_level(GPIO_BUZZER, 1);
            vTaskDelay(pdMS_TO_TICKS(100));
            gpio_set_level(GPIO_BUZZER, 0);
        }

        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);//Wait for interrupt signal
        buttons_interrupts_disable();
        turn_off_leds();

        if(time_button_clicked<=test_time) {
            print_falstart();
            continue;
        }
        uint64_t final_time = time_button_clicked-test_time;


        if(mode==0 && button_id != button_clicked) {
            send_byte(0x80 | 0x00, false); //Set cursor position to first line
            lcd_write_line("Nieprawidlowy");

            send_byte(0x80 | 0x40, false); //Set cursor position to second line
            lcd_write_line("Przycisk");
            
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        //Cancel if reactiontime is faster than medically possible
        if (final_time < 100000) {
            print_falstart();
            continue;
        }

        send_byte(0x80 | 0x00, false); //Set cursor position to first line
        lcd_write_line("Czas reakcji:");

        char final_time_char[17];
        time_to_sting(final_time,final_time_char, sizeof(final_time_char));
        send_byte(0x80 | 0x40, false); //Set cursor position to second line
        lcd_write_line(final_time_char);
        total_time += final_time;
        counter++;

        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    send_byte(0x80 | 0x00, false); //Set cursor position to first line

    if(counter>0) {
        lcd_write_line("Sredni czas:");
        total_time = total_time/counter;
        char final_time_char[17];
        time_to_sting(total_time,final_time_char, sizeof(final_time_char));
        send_byte(0x80 | 0x40, false); //Set cursor position to second line
        lcd_write_line(final_time_char);
    } else {
        lcd_write_line("Poprawne");
        send_byte(0x80 | 0x40, false); //Set cursor position to second line
        lcd_write_line("Wykonania: 0");
    }

    vTaskDelay(pdMS_TO_TICKS(4000));
    program_state = MENU;
}

void main_program() {
    while(1){
        switch (program_state){
            case MENU:
                menu_mode();
                break;
            case LEDS:
                leds_mode();
                break;
            case SOUND:
                sound_mode();
                break;
            case MIXED:
                mixed_mode();
                break;
        }
    }
}

void app_main() {
    i2c_master_bus_handle_t i2c_bus = NULL;
    i2c_master_bus_config_t bus_config = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .i2c_port = -1, //-1 allow for automatic selection of i2c controller and we use only one in project
        .sda_io_num = 8,
        .scl_io_num = 9,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &i2c_bus));

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = 0x27,
        .scl_speed_hz = 100000,
    };
    ESP_ERROR_CHECK(i2c_master_bus_add_device(i2c_bus, &dev_cfg, &lcd));

    gpio_install_isr_service(0);
    debounce_timer = xTimerCreate("btn_db", pdMS_TO_TICKS(20), pdFALSE, NULL, debounce_timer_cb);

    init_lcd();
    init_gpios();
    main_program();
}