#pragma once
static const int spi_cpha0_program;
static inline uint pio_add_program(PIO pio, const int *program) { (void)pio; (void)program; return 0; }
static inline void pio_spi_init(PIO pio, uint sm, uint at, uint bits, float clkdiv, bool cpha, bool cpol, uint sck, uint mosi, uint miso)
{
    (void)at; (void)bits; (void)cpha; (void)cpol; (void)sck; (void)mosi; (void)miso;
    pio_sm_set_clkdiv(pio, sm, clkdiv);
}
