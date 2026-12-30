/*
 * This is used by the C output mode of the 68k assembler.
 * Loads 68k executable into m68k memory and applies all the relocations.
 * Executable is in an atari .prg format.
 */

#include "host.h"
#include "src/paths.h"

# ifdef M68K_DEBUG
int line_no;
# endif /* M68K_DEBUG */

/* m68000 state ----------------------------------------------------- */
s8 m68kram[ADDRESS_SPACE + 4];
union Reg Regs[16];
/* status flags */
/* it is an optimisation that instead of having a Z (zero) flag we have
 * an nZ (not zero) flag, because this way we can usually just stick
 * the result in nZ. */
s32 N,nZ,V,C,X;
s32 bN,bnZ,bV,bC,bX;
s32 rdest; /* return address from interrupt. zero if none in service */
s32 exceptions_pending;
s32 exceptions_pending_nums[32];
u32 exception_handlers[32];
char *STRam;


void SetReg (int reg, int val)
{
	Regs[reg]._s32 = val;
}

int GetReg (int reg)
{
	return Regs[reg]._s32;
}
int MemReadLong (p68K pos)
{
#ifdef M68K_DEBUG
	BOUNDS_CHECK (pos,4);
#endif /* M68K_DEBUG */
	return do_get_mem_long ((u32 *)(m68kram+M68K_ADDR (pos)));
}
short MemReadWord (p68K pos)
{
#ifdef M68K_DEBUG
	BOUNDS_CHECK (pos,2);
#endif /* M68K_DEBUG */
	return do_get_mem_word ((u16 *)(m68kram+M68K_ADDR (pos)));
}
char MemReadByte (p68K pos)
{
#ifdef M68K_DEBUG
	BOUNDS_CHECK (pos,1);
#endif /* M68K_DEBUG */
	return do_get_mem_byte ((u8 *)(m68kram+M68K_ADDR (pos)));
}
void MemWriteByte (p68K pos, int val)
{
#ifdef M68K_DEBUG
	BOUNDS_CHECK (pos,1);
#endif /* M68K_DEBUG */
	do_put_mem_byte ((u8 *)(m68kram+M68K_ADDR (pos)), (u8)val);
}
void MemWriteWord (p68K pos, int val)
{
#ifdef M68K_DEBUG
	BOUNDS_CHECK (pos,2);
#endif /* M68K_DEBUG */
	do_put_mem_word ((u16 *)(m68kram+M68K_ADDR (pos)), (u16)val);
}
void MemWriteLong (p68K pos, int val)
{
#ifdef M68K_DEBUG
	BOUNDS_CHECK (pos,4);
#endif /* M68K_DEBUG */
	do_put_mem_long ((u32 *)(m68kram+M68K_ADDR (pos)), (u32)val);
}

/*
int GetZFlag () { return !nZ; }
int GetNFlag () { return N; }
int GetCFlag () { return C; }
int GetVFlag () { return V; }
int GetXFlag () { return X; }
void SetZFlag (char val) { nZ = !val; }
*/

/* Exceptions are flagged by other threads (the 50Hz timer) and taken by the
 * one running the 68k code, hence the atomic operations. Losing count left
 * the vblank pending for good, and the game clock running wild. */
void FlagException (int num)
{
	if (exception_handlers[num]) {
		__atomic_add_fetch (&exceptions_pending_nums[num], 1, __ATOMIC_SEQ_CST);
		__atomic_or_fetch (&exceptions_pending, 1<<num, __ATOMIC_SEQ_CST);
	}
}

/* Is there an exception 'num' to handle? If so, it is taken off the count. */
int TakeException (int num)
{
	int left = __atomic_sub_fetch (&exceptions_pending_nums[num], 1, __ATOMIC_SEQ_CST);

	if (left > 0) return 1;

	__atomic_and_fetch (&exceptions_pending, ~(1<<num), __ATOMIC_SEQ_CST);
	/* flagged with none to take, just after the last one was taken */
	if (left < 0) __atomic_add_fetch (&exceptions_pending_nums[num], 1, __ATOMIC_SEQ_CST);
	/* flagged again in the meantime: the line above may have hidden it */
	if (__atomic_load_n (&exceptions_pending_nums[num], __ATOMIC_SEQ_CST) > 0)
		__atomic_or_fetch (&exceptions_pending, 1<<num, __ATOMIC_SEQ_CST);

	return left == 0;
}

/* bin loader (in-place) ------------------------------------------------------- */
static s32 buf_pos;

static s32 get_fixup (s32 reloc, s32 code_end)
{
	s32 old_bufpos;
	s32 next;
	static s32 reloc_pos;

	old_bufpos = buf_pos;
	if (reloc == 0) {
		buf_pos = code_end;
		reloc = rdlong (buf_pos);
		buf_pos += 4;
		reloc_pos = buf_pos;
		buf_pos = old_bufpos;
		if (reloc == 0) return 0;
		else return reloc+0x1c+LOAD_BASE;
	} else {
		buf_pos = reloc_pos;
again:
		next = (u8)rdbyte (buf_pos);
		buf_pos++;
		if (next == 0) {
			buf_pos = old_bufpos;
			return 0;
		} else if (next == 1) {
			reloc += 254;
			goto again;
		}
		else reloc += next;
		reloc_pos = buf_pos;
		buf_pos = old_bufpos;
		return reloc;
	}
}

void load_binfile (const char *bin_filename)
{
	s32 reloc, next, pos, code_end, len, i = 0;
	FILE *f;

	bin_filename = Paths_Resource (bin_filename);
	if ((f = fopen (bin_filename, "r")) == NULL) {
		fprintf (stderr, "Error opening 68k-binary '%s'\n", bin_filename);
		//SDL_Quit ();
		exit (-2);
	}
	fseek (f, 0, SEEK_END);
	len = ftell (f);
	fseek (f, 0, SEEK_SET);
	assert (len+LOAD_BASE < MEM_SIZE);
	if (fread (m68kram+LOAD_BASE, 1, len, f) != len) {
		fprintf (stderr, "Error reading 68k-binary '%s'\n", bin_filename);
		exit (-2);
	}
	fclose (f);
	
	buf_pos = LOAD_BASE + 2;
	code_end = LOAD_BASE + 0x1c + rdlong (buf_pos);
	
	i=0;
	reloc = get_fixup (0, code_end);
	while (reloc) {
		i++;
		pos = buf_pos;
		/* address to be modified */
		buf_pos = reloc;
		next = rdlong (buf_pos);
		next += LOAD_BASE;
		wrlong (buf_pos, next);
		if (next > code_end) {
			fprintf (stderr, "Reloc 0x%x (0x%x) out of range..\n", next, reloc+LOAD_BASE);
		}
		buf_pos = pos;
		reloc = get_fixup (reloc, code_end);
	}
	fprintf (stderr, "%s: 0x%x bytes (code end 0x%x), %d fixups; loaded at 0x%x.\n", bin_filename, len, code_end, i, LOAD_BASE);
}

#ifdef M68K_DEBUG
void m68k_print_line_no ()
{
	printf ("Hello. At fe2.s line %d.\n", line_no);
	fflush (stdout);
}
#endif /* M68K_DEBUG */
