// FILE: kernel/drivers/uart_pl011.c
// The ARM PL011 UART of the QEMU AArch64 virt machine, polled for output and interrupting on input

#include "tty.h"
#include "kernel.h"

#define UART_REG(off) (*(volatile uint32_t *)(MMIO_VA(PLAT_UART_BASE) + (off)))
#define UART_DR       UART_REG(0x00)
#define UART_FR       UART_REG(0x18)
#define UART_IMSC     UART_REG(0x38)
#define UART_ICR      UART_REG(0x44)
#define UART_FR_RXFE  (1U << 4)
#define UART_FR_TXFF  (1U << 5)
#define UART_INT_RX   (1U << 4) // Receive
#define UART_INT_RT   (1U << 6) // Receive timeout

void uart_putc(char ch)
{
    while (UART_FR & UART_FR_TXFF) {
    }
    UART_DR = (uint8_t)ch;
}

bool uart_rx_ready(void)
{
    return (UART_FR & UART_FR_RXFE) == 0;
}

uint8_t uart_getc(void)
{
    return (uint8_t)(UART_DR & 0xff);
}

void uart_rx_irq(bool on)
{
    UART_ICR = UART_INT_RX | UART_INT_RT;
    UART_IMSC = on ? UART_INT_RX | UART_INT_RT : 0;
}
