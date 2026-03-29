from pathlib import Path

root = Path(__file__).resolve().parent.parent / "source"
(root / "assets_generated.h").write_text(
    '#ifndef ASSETS_GENERATED_H\n'
    '#define ASSETS_GENERATED_H\n\n'
    '#define APP_BANNER "DSi FTP Server"\n'
    '#define APP_SUBTITLE "Passive-mode FTP file server"\n\n'
    '#endif\n',
    encoding='utf-8'
)
(root / "assets_generated.c").write_text('#include "assets_generated.h"\n', encoding='utf-8')
print('Generated assets_generated.c/h')
