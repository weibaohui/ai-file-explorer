# Third party software

CUI includes the following works. Their licenses apply to those parts.
In `FileExplorer.app`, the full license texts and this notice live together in
`Contents/Resources/licenses/`; their file names are in the last column.

| Component | Where in CUI | License | License file in this bundle |
|---|---|---|---|
| Inter (Rasmus Andersson) | `assets/fonts/Inter-*.ttf`, embedded in `src/cui_font_data.c` | SIL Open Font License 1.1 | `LICENSE-Inter.txt` |
| Geist and Geist Mono (Vercel) | `assets/fonts/Geist*.ttf`, embedded | SIL Open Font License 1.1 | `LICENSE-Geist.txt` |
| Lucide icons | `assets/fonts/Lucide-CUI.ttf`, embedded; `include/cui/cui_icons.h` | ISC | `LICENSE-Lucide.txt` |
| Unicode 17.0.0 data (Unicode, Inc.) | Generated `src/cui_bidi_data.h`, `src/cui_joining.h` and `src/cui_emoji_data.h` (emoji names and order from emoji-test.txt); generators in `tools/` | Unicode License V3 | `LICENSE-Unicode.txt` |
| stb_truetype, stb_image, stb_image_write, stb_rect_pack (Sean Barrett) | CUI `third_party/` | Public domain (or MIT) | license text in the stb headers |

The fonts are subsets of the originals (Latin, Latin-1, Latin Extended-A and common symbols). Under the OFL the subsets keep their original names only as embedded data; they are not distributed as separate font products.
