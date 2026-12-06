E.A.S.T Co. favicon update

Included:
- Updated index.html with favicon, Apple touch icon, web manifest, and theme-color metadata.
- PNG favicon sizes (16, 32, 48), multi-size favicon.ico, Apple touch icon (180), and Android icons (192, 512).

Deployment:
1. Back up your current Firebase Hosting public directory.
2. Copy the files in this package into the exact directory configured as `hosting.public` in your existing firebase.json (do not replace firebase.json).
3. From your existing Firebase project root, run: firebase deploy --only hosting
4. Verify: https://east-co.web.app/favicon.ico and https://east-co.web.app/favicon-48x48.png

This package does not include or modify firebase.json because the existing project configuration was not provided.
