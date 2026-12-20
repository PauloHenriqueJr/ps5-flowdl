# Changelog

Todas as mudanças notáveis do **FlowDL** são documentadas neste arquivo.

## [v1.0.0] - 2026-12-20

Primeira versão estável do FlowDL para PlayStation 5 desbloqueado.

- Motor **libSceHttp (HTTP/1.1)** com 121 certificados raiz Mozilla embutidos e **janela deslizante sequencial (2 MB)** suportando até **64 conexões keep-alive simultâneas** em SSD interno (`/data`) e SSD/HD externo USB/exFAT (`/mnt/usb*`).
- Testado em arquivos acima de 126 GB direto no SSD externo USB com 64 conexões ativas do início ao fim.
- Progresso, velocidade (`MB/s`), ETA e conexões ativas atualizados em tempo real desde o 1º byte recebido, com pausa/cancelamento instantâneos e retomada segura (`FWDLWIN1`).
- Captura automática de links diretos no navegador do PS5 (`catch.c`) com snapshot completo pré-abertura, filtro inteligente por domínio/extensão e retorno automático ao painel.
- Suporte opcional (opt-in) a **Real-Debrid**, **TorBox**, **AllDebrid** e **Premiumize**, com mensagens de erro claras em português e botão **Baixar sem Debrid**.
- Interface web responsiva 100% ES5 (compatível com o navegador do PS5 e celulares), QR Code offline, destaque automático do maior armazenamento, aviso de troca de porta USB e atalho nativo na aba **Mídia** (`FLWD00001`).
- Catálogo oficial para **Payload Manager NG** (`payloads.json` + `payload_icons.json`) com logo compacto RGBA.
