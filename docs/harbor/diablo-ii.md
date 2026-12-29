# Diablo II: Resurrected graphics

For Switch title `0100726014352000`, Harbor leaves the guest NVN bootstrap
untouched. On version 1.0.35.0, enabling the interceptor produced stretched
geometry across characters and scenery after returning to character selection.
This also affected offline play. Turning off interception kept the remastered
view intact through repeated town visits in a desktop Vulkan comparison.

The application loader reads the title ID from metadata before computing the
NSO layout. It passes the same interception flag when measuring and loading
each module because interception reserves extra pages. Standalone NSOs and
other titles retain the existing global behavior. Setting `HARBOR_NVN_HLE=1`
does not override the title exception.

## Regression check

1. Start Harbor with default graphics hook settings. Launch the game and
   check the loader log for `using guest NVN for remastered geometry`.
   No bootstrap hook should be installed for this application.
2. Keep remastered graphics selected. Enter town, move, save and exit, and
   repeat without closing the game. Check the character, ground and
   buildings after each transition, including character selection.
3. Repeat with a private online game. Compare against offline play to
   distinguish rendering failures from delayed gameplay updates.
4. Launch another supported title with NVN HLE enabled and check that
   the SDK hook still installs.
