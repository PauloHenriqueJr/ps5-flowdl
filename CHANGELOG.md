# Changelog

Todas as mudanças relevantes do **FlowDL** são documentadas aqui.

## [v1.1.2] - 2026-12-19
- Compatibilidade total de símbolos com PS5 FW 13.60 (`statfs`, `lseek`+`write`, IPv4 sem `inet_pton`/`inet_ntoa`, `sceAppInstUtilAppInstallAll`).
- Breadcrumb imediato em `/data/flowdl/boot.txt` para diagnóstico de boot.

## [v1.1.1] - 2026-12-19
- Correção crítica: migração de `libSceHttp.sprx` para **`libSceHttp2.sprx`** (mesma pilha usada pelo SaveHarbor), resolvendo o abort no carregamento antes de `main()` no PS5.

## [v1.1.0] - 2026-12-19
- Atalho nativo na aba Mídia do PS5 (`FLWD00001`) com ícone próprio `256×256` RGBA.
- QR Code offline em SVG para abrir o painel no celular + botão **Copiar link**.
- Motor multi-conexão até **64 conexões** com suporte direto a SSD interno (`/data`) e externo (`/mnt/usb0`, `/mnt/usb1`, `/mnt/ext0`).
- Escrita serializada em blocos de **1 MB** para evitar travamento em USB/exFAT.
- Retomada exata por segmento (`/data/flowdl/seg_<id>.bin`) e pausa/cancelamento instantâneo.
- Catálogo oficial do Payload Manager NG (`payloads.json` + `payload_icons.json`).

## [v1.0.0] - 2026-12-19
- Primeira versão do FlowDL: painel web offline na porta `8135`, fila persistente, pausa/cancelamento instantâneo, detecção de HTML, checagem de espaço livre, navegador de arquivos e logs ao vivo.
