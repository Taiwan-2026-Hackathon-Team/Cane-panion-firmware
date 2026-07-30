/* Bare GPIO shell: no peripheral driver claims any pin, so every header pin
 * can be probed for whether a sensor is actually attached to it. */
#include <zephyr/kernel.h>
#include <stdio.h>

int main(void)
{
	printf("pinsweep: gpio shell ready\n");
	return 0;
}
