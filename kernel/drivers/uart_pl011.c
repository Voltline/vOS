// FILE: kernel/drivers/uart_pl011.c
// The ARM PL011 UART of the QEMU AArch64 virt machine, polled for output and interrupting on input

#include "tty.h"
#include "kernel.h"

#define UART_REG(off) (*(volatile uint32_t *)(MMIO_VA(PLAT_UART_BASE) + (off)))
#define UART_DR       UART_REG(0x00)
#define UART_FR       UART_REG(0x18)
#define UART_IMSC     UART_REG(0x38)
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

// Only the mask changes. The receive and receive-timeout interrupts clear themselves when reading
// empties the FIFO; clearing them through UARTICR after the caller drained it would also clear
// one for a character that arrived just after, which would then wait in the FIFO with no
// interrupt to announce it.
void uart_rx_irq(bool on)
{
    UART_IMSC = on ? UART_INT_RX | UART_INT_RT : 0;
}
