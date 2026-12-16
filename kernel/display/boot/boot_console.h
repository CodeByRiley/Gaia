#ifndef BOOT_CONSOLE_H
#define BOOT_CONSOLE_H

void boot_console_init(void);
void boot_console_putchar(char c);
void boot_console_write(const char *str);
void boot_console_disable(void);
int boot_console_active(void);

#endif /* BOOT_CONSOLE_H */
