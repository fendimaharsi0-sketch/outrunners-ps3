/* ROM provisioning for the PS3 port (b41-romprov).
 *
 *    First run: find the user's own MAME 'orunners' ROM set, unpack it to
 *    USRDIR/rom/, verify it, and gate on rom/ afterwards — so the PKG ships
 *    no ROM-derived data (BYOG). Design: workspace/outrunners-ps3/
 *    ROM_PROVISION_DESIGN.md. Step 1 here is the provisioning (scan + unzip
 *    + verify + gate + wait screen); the Shape B extractor is a stub until
 *    step 2, and the PKG still carries the pre-extracted assets.
 */
#ifndef PS3_ROM_PROVISION_H
#define PS3_ROM_PROVISION_H

/* Run the first-run ROM flow before assets_load: gate on rom/, else scan the
   roots, unzip and verify the set, else wait for the user to provide one.
   Returns 0 to proceed to assets_load, 1 to quit to XMB (user pressed Start
   on the wait screen). */
int rom_provision_run(void);

#endif
