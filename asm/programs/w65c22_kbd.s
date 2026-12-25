        cpu 6301

        include ../stdlib.inc

        SECTION w65c22_kbd_program
        PUBLIC w65c22_kbd_start

w65c22_kbd_start:
        clr GRAPHICS_CLEAR
        ldx #0
        ldb timer_ticks

.loop:
        lda timer_ticks
        sba
        beq +
        ldb timer_ticks
        inx
        cpx #40
        bne +
        jsr timeout
+
        jsr getchar
        beq .loop
        jsr putchar
        bra .loop

timeout:
        psh a

        ldx #x_string
        jsr putstring
        lda IO_IFR
        jsr putchar_bin

        inx
        jsr putstring
        lda IO_PCR
        jsr putchar_bin
        lda #'\n'
        jsr putchar

        pul a
        ldx #0
        rts

x_string:
        byt "\nIFR: \0\nPCR: \0"

        ENDSECTION
