; ---------------------------------------------------------------------------
; lowlevel.asm - hand-written eZ80 routines for the lock screen
; ---------------------------------------------------------------------------
	assume	adl=1

	section	.text

; ---------------------------------------------------------------------------
; unsigned int lock_hash(const void *data, uint8_t len, unsigned int seed);
;
; 24-bit rotate/xor/add mixing hash.  For every input byte:
;     h = rotl24(h, 5)
;     h.low ^= byte
;     h += 0x9E3779
; followed by a short avalanche step.  Result returned in HL.
; Only clobbers AF, BC, DE, HL (IX/IY preserved, as the C ABI requires).
; ---------------------------------------------------------------------------
	public	_lock_hash
_lock_hash:
	ld	hl, 3
	add	hl, sp
	ld	de, (hl)		; de = data
	inc	hl
	inc	hl
	inc	hl
	ld	b, (hl)			; b  = len
	inc	hl
	inc	hl
	inc	hl
	ld	hl, (hl)		; hl = seed
	inc	b
	jr	.next
.loop:
	ld	c, 5
.rotate:
	add	hl, hl			; shift left, bit 23 -> carry
	jr	nc, .nocarry
	inc	hl			; wrap carry into bit 0
.nocarry:
	dec	c
	jr	nz, .rotate
	ld	a, (de)
	inc	de
	xor	a, l
	ld	l, a
	push	de
	ld	de, $9E3779
	add	hl, de
	pop	de
.next:
	djnz	.loop

	; avalanche: fold the upper byte into the low bytes
	; (ADL push/pop move 3 bytes; offsetting SP by one lands the
	;  upper byte of HL in A, then SP is restored)
	push	hl
	inc	sp
	pop	af			; a = bits 16..23 of hl
	dec	sp
	xor	a, l
	ld	l, a
	ld	a, h
	xor	a, $5A
	add	a, l
	ld	h, a
	ret

; ---------------------------------------------------------------------------
; void lock_wipe(void *data, uint8_t len);
;
; Zeroes a buffer (used to clear typed passcode digits from RAM).
; ---------------------------------------------------------------------------
	public	_lock_wipe
_lock_wipe:
	pop	de			; return address
	pop	hl			; data
	pop	bc			; c = len
	push	bc
	push	hl
	push	de
	ld	a, c
	or	a, a
	ret	z
	ld	b, a
	xor	a, a
.wipe:
	ld	(hl), a
	inc	hl
	djnz	.wipe
	ret

; ---------------------------------------------------------------------------
; void lock_power_off(void);
;
; Turns the calculator off until [ON] is pressed, then returns, so the
; program wakes straight back into the lock screen (the OS's own power-off
; would quit the program and wake to the home screen).
;
;   1. boot_TurnOff (TI's boot code): backlight brightness to minimum, then
;      backlight power cut (port 05h bits 4/6), LCD panel put to sleep, LCD
;      controller disabled. Port 05h can't be written safely from a program,
;      so we let the privileged boot code do it.
;   2. CPU slowed to 6 MHz, every interrupt masked except the ON key, then
;      HALT: the CPU stops until ON is pressed. (6 MHz is only safe with the
;      LCD off: the LCD controller can't read the frame buffer fast enough.)
;   3. boot_TurnOn: panel, LCD controller and backlight power back on (in the
;      OS's 16 bpp mode), then the program's LCD settings are put back.
;      The caller re-sends the palette.
;
; Call with ON latching disabled (kb_DisableOnLatch) so bit 0 of ON_STATE
; ($F00020, what keypadc's kb_On reads) is the live state of the ON key.
; Don't poll the interrupt controller's raw status ($F00000) for this: the
; OS sets the ON interrupt to latch, so that bit stays set after ON is let go
; and a "wait for release" loop on it never ends.
; ---------------------------------------------------------------------------
ON_STATE	:= $F00020		; bit 0 = ON key held (live)
INT_ENABLE	:= $F00004
INT_ACK		:= $F00008
LCD_UPBASE	:= $E30010
LCD_CONTROL	:= $E30018
BACKLIGHT	:= $F60024
ON_FLAGS	:= $D00089		; os flags group 9, bit 4 = onInterrupt
BOOT_TURNON	:= $000384
BOOT_TURNOFF	:= $000388
BOOT_6MHZ	:= $00039C		; leave interrupts disabled
BOOT_48MHZ	:= $0003A0

	public	_lock_power_off
_lock_power_off:
	push	ix			; C frame pointer; boot code may use it
	push	iy

	call	.wait_on_release	; the ON press that asked for power-off

	; save what boot_TurnOn will overwrite
	ld	a, (BACKLIGHT)
	push	af
	ld	hl, (LCD_CONTROL)
	push	hl
	ld	hl, (LCD_UPBASE)	; graphx's current front buffer
	push	hl

	call	BOOT_TURNOFF		; backlight off, panel asleep, LCD off
	call	BOOT_6MHZ		; slow the CPU now that the LCD isn't reading RAM

	di
	ld	hl, (INT_ENABLE)
	push	hl
	ld	hl, 1			; only the ON key may wake us
	ld	(INT_ENABLE), hl
	ld	(INT_ACK), hl		; drop the latched ON from the press that got us here
	ei
	halt				; CPU stopped until ON is pressed
	di
	pop	hl
	ld	(INT_ENABLE), hl	; restore the interrupt mask
	call	BOOT_48MHZ		; full speed before the LCD comes back
	ei

	call	BOOT_TURNON		; panel, LCD and backlight power back on

	pop	hl
	ld	(LCD_UPBASE), hl	; program's frame buffer and 8 bpp mode
	pop	hl
	ld	(LCD_CONTROL), hl
	pop	af
	ld	(BACKLIGHT), a		; program's brightness

	call	.wait_on_release	; don't let the waking press leak through
	ld	hl, 1
	ld	(INT_ACK), hl		; clear the latched ON from the waking press
	ld	hl, ON_FLAGS
	res	4, (hl)			; clear onInterrupt (avoids ERR:BREAK)

	pop	iy
	pop	ix
	ret

.wait_on_release:
	ld	a, (ON_STATE)
	rra
	jr	c, .wait_on_release
	ret

; ---------------------------------------------------------------------------
; void lock_pack_1bpp(uint8_t *buf);
;
; Packs a 320x240 8 bpp frame (76,800 bytes) into a 1 bpp frame (9,600
; bytes) in place, for the low-power always-on clock: any non-zero pixel
; becomes a 1 bit. Writing never overtakes reading (byte k is written after
; source bytes 8k..8k+7 are read), so one buffer is enough.
;
; Bit order: the first pixel of each group of 8 goes in bit 0, matching the
; LCD controller's little-endian pixel order (lcd_Control bit 10 = 0, as
; graphx leaves it). If the clock ever showed up mirrored in 8-pixel strips,
; changing "rr c" to "rl c" would flip the order.
; ---------------------------------------------------------------------------
	public	_lock_pack_1bpp
_lock_pack_1bpp:
	pop	de			; return address
	pop	hl			; buf
	push	hl
	push	de
	push	hl
	pop	de			; de = destination = start of buf
	ld	bc, 320 * 240 / 8
.pack_byte:
	push	bc
	; 8 pixels, unrolled and branch-free: "add a, $FF" sets carry exactly
	; when the pixel is non-zero; "rr c" shifts that bit in from the top
	repeat 8
	ld	a, (hl)
	inc	hl
	add	a, $FF
	rr	c
	end repeat
	ld	a, c
	ld	(de), a
	inc	de
	pop	bc
	dec	bc
	ld	a, b			; bc < 65536, so testing b and c is enough
	or	a, c
	jr	nz, .pack_byte
	ret

; ---------------------------------------------------------------------------
; void lock_wait_irq(void);
;
; Sleeps until an interrupt: EI and HALT back to back (an interrupt is only
; taken after the instruction following EI, so one that is already pending
; wakes the HALT at once instead of slipping in between and being missed),
; then DI so the caller can restore its interrupt setup undisturbed.
; ---------------------------------------------------------------------------
	public	_lock_wait_irq
_lock_wait_irq:
	ei
	halt
	di
	ret
