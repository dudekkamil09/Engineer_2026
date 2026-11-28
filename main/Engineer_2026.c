#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "driver/i2c_master.h"
#include "driver/gpio.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static i2c_master_dev_handle_t lcd;
enum PROGRAM_STATES {MENU, LEDS, SOUND, MIXED};
int program_state = MENU;

#define RS (1 << 0)
#define EN (1 << 2)
#define BL (1 << 3)
#define GPIO_CHANGE_MODE_BUTTON 18
#define GPIO_SELECT_MODE_BUTTON 17
#define GPIO_LED_LEFT_HAND 1
#define GPIO_BUTTON_LEFT_HAND 2
#define GPIO_LED_RIGHT_HAND 42
#define GPIO_BUTTON_RIGHT_HAND 41
#define GPIO_LED_LEFT_FOOT 40
#define GPIO_BUTTON_LEFT_FOOT 39
#define GPIO_LED_RIGHT_FOOT 38
#define GPIO_BUTTON_RIGHT_FOOT 37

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
    vTaskDelay(pdMS_TO_TICKS(5));
    pulse_en(0x30);
    esp_rom_delay_us(150);
    pulse_en(0x30);
    esp_rom_delay_us(150);
    pulse_en(0x20);
    esp_rom_delay_us(150);

    send_byte(0x28, false);
    send_byte(0x0C, false);
    send_byte(0x01, false);
    vTaskDelay(pdMS_TO_TICKS(2));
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
        GPIO_BUTTON_RIGHT_FOOT
    };

    static const int output_pins[] = {
        GPIO_LED_LEFT_HAND,
        GPIO_LED_RIGHT_HAND,
        GPIO_LED_LEFT_FOOT,
        GPIO_LED_RIGHT_FOOT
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
                vTaskDelay(pdMS_TO_TICKS(25));
                if(gpio_get_level(input) == 0) {
                    return input;
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

//Waits until the button is released to avoid repeated triggers
void wait_for_button_release(int button_id) {
    gpio_num_t button = (gpio_num_t)button_id;
    while(1) {
        if(gpio_get_level(button) == 1) {
            vTaskDelay(pdMS_TO_TICKS(25));
            if(gpio_get_level(button) == 1) {
                return;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

//Main menu which allows to choose test mode
void menu_mode() {
    char *mode[] = {"Wizualny", "Akustyczny", "Mieszany"};
    int mode_id = 0;

    send_byte(0x80 | 0x00, false); //Set cursor position to 00
    lcd_write_line("Wybierz tryb:");

    while(1) {
        send_byte(0x80 | 0x40, false); //Set cursor to next line
        lcd_write_line(mode[mode_id]);

        int button_id = wait_for_input((int[]){GPIO_CHANGE_MODE_BUTTON,GPIO_SELECT_MODE_BUTTON}, 2);
        switch (button_id){
            case GPIO_CHANGE_MODE_BUTTON:
                mode_id = (mode_id+1)%3;
                break;
            case GPIO_SELECT_MODE_BUTTON:
                wait_for_button_release(button_id);
                program_state = mode_id+1;
                return;
        }
        wait_for_button_release(button_id);
    }
}

void leds_mode() {

}

void sound_mode() {

}

void mixed_mode() {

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
    
    init_lcd();
    init_gpios();
    main_program();
}