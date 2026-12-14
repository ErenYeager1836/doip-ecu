/* cpuhog.c - trivial CPU burner used only to load the QNX guest during the
 * scheduling test. Build for QNX with qcc and run at low RT priority:
 *   qcc -Vgcc_ntox86_64 -O2 tools/cpuhog.c -o cpuhog
 *   on -p 10 /tmp/cpuhog &
 */
int main(void)
{
    volatile unsigned long x = 0;
    for (;;) {
        x++;
    }
    return (int)x;
}
