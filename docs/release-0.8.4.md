# AMPEDUP! 0.8.4

The optional HD Texture Pack now covers 34 materials, up from 23 in 0.8.3. Enable **Options → Graphics → HD Texture Pack** to try the new snow and tree detail. Original remains the default for a fresh installation.

- **Snow and board trails.** Finer board tracks, powder detail, wind-pressed snow and snow along ramp edges.
- **Winter trees.** More detail on nearby pine foliage, snowy branches and snow-covered trunks. The trunk treatments cover 11 courses and the branch treatments cover eight. Snow Summit retains its darker tree colors. The added branch and trunk detail blends back to the original texture levels at a distance.
- **Graphics compatibility.** The renderer accepts the additional board-trail and powder textures and applies the HD pack correctly with anisotropic filtering off.
- **Smaller source art.** Several generation inputs now store the grayscale channels the build uses. Retired swatches have been removed.
- **Download recovery.** Setup retries interrupted or invalid tool downloads up to three times, applies a timeout to the complete transfer and verifies the SHA-256 before using each archive.
- **Setup.** Both Windows installers and RecompLauncher preparation build the updated game from your own supported disc. RecompLauncher preparation has a new revision so existing installations can rebuild.

[See the new Original and HD comparisons](screenshots/hd-pack/README.md#084-winter-trees).

## Validation

The installed 34-material DEV candidate had course checks on all 11 courses. The December 8 display checks passed in 4:3 at 1× and 21:9 at 4×. The game rebuilt after the workspace move, passed all 13 native regression tests and completed a muted 21:9 replay at 4×. These checks cover selected replay sections, rather than every possible route or live-controller action.

Potato Mode with HD textures off averaged 29.90 displayed FPS over 21 measured seconds on Intel UHD 770 with two logical CPUs at 100 Hz. Its slowest five-second window averaged 29.6 FPS. There were 31 displayed intervals above 45 ms and a maximum of 70.04 ms. Frame pacing on slower hardware still needs improvement.
