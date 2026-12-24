// FILE: kernel/drivers/uart_ns16550.c
// The NS16550A UART of the QEMU RISC-V virt machine, polled for output and interrupting on input

#include "tty.h"
#include "kernel.h"
#include "mm.h"

#define UART_REG(n)   (*(volatile uint8_t *)(MMIO_VA(PLAT_UART_BASE) + (n)))
#define UART_RBR      UART_REG(0)
#define UART_THR      UART_REG(0)
#define UART_IER      UART_REG(1)
#define UART_LSR      UART_REG(5)
#define UART_IER_RX   0x01U
#define UART_LSR_DR   0x01U
#define UART_LSR_THRE 0x20U

void uart_putc(char ch)
{
    while (!(UART_LSR & UART_LSR_THRE)) {
    }
    UART_THR = (uint8_t)ch;
}

bool uart_rx_ready(void)
{
    return (UART_LSR & UART_LSR_DR) != 0;
}

uint8_t uart_getc(void)
{
    return UART_RBR;
}

void uart_rx_irq(bool on)
{
    UART_IER = on ? UART_IER_RX : 0;
}
