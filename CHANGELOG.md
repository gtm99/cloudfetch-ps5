# Changelog

## v0.8.1
- Update checks: if no release is found or GitHub can't be reached, try again after 10 minutes (was 1 hour), and check every 6 hours (was daily).
- The ELF now always reports the version it was built as.

## v0.8.0
- Large files download in parallel pieces (4 connections by default, 1 to 8 in Settings). Each piece resumes on its own.
- Send links from your phone: open `http://<ps5-ip>:9595/send`, or add "Send to PS5" to the Android share menu (see README).
- CloudFetch updates itself from this repository's releases, and refreshes the home-screen app.
- After extracting, nested game folders and images are moved up for ShadowMountPlus, `.pkg` files inside are installed, and archives inside archives are extracted.
- Home-screen app PPSA99595: copy the `PPSA99595` folder from `PPSA99595.zip` to `/data/homebrew/`.

## v0.5.0
- First version.
