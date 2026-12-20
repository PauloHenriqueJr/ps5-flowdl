Versão estável do **FlowDL** para PlayStation 5 desbloqueado!

## Como usar

1. Encerre qualquer versão anterior do FlowDL antes de atualizar.
2. Instale pelo **Payload Manager NG** usando a fonte oficial (`https://raw.githubusercontent.com/PauloHenriqueJr/ps5-flowdl/main/payloads.json`) ou execute `FlowDL_v1.1.0.elf` manualmente.
3. Ao iniciar, o FlowDL registra automaticamente o atalho **FlowDL (`FLWD00001`)** na aba **Mídia** da tela inicial do PS5 e exibe uma notificação com o endereço do painel.
4. Abra o painel direto pela aba **Mídia** do PS5, pelo navegador do computador/celular em `http://<IP-do-PS5>:8135/` ou escaneando o **QR Code offline** exibido no próprio painel.

## Novidades da v1.1.0

- **Atalho nativo na aba Mídia (`FLWD00001`):** instala automaticamente `param.json` e o ícone próprio `icon0.png` (256×256 RGBA) na aba **Mídia**, abrindo `http://127.0.0.1:8135/` com um clique.
- **QR Code offline para celular + botão Copiar link:** gera o QR Code do endereço `http://<IP-do-PS5>:8135/` localmente em SVG (zero CDN externa) para enviar links de download direto pelo celular.
- **Motor multi-conexão até 64 conexões simultâneas:** escolha `Auto`, `1`, `4`, `8`, `16`, `32` ou **`64` conexões**, com pools nativos ampliados (`16 MB` net / `24 MB` SSL / `16 MB` HTTP).
- **Suporte direto a SSD interno e externo USB:** grava normalmente em `/data`, `/mnt/usb0`, `/mnt/usb1` e `/mnt/ext0`, usando **buffers de 1 MB por worker com escrita serializada (`pwrite`)** para evitar o travamento de I/O aleatório em discos USB/exFAT.
- **Pausa e cancelamento instantâneos:** aborta todas as requisições ativas simultaneamente via `sceHttpAbortRequestForce` e descarrega os buffers com segurança antes de encerrar.
- **Retomada exata por segmento (Resume):** persiste a fila em `/data/flowdl/queue.json` de forma atômica e o progresso de cada conexão em `/data/flowdl/seg_<id>.bin`.
- **Proteção contra páginas HTML e falta de espaço:** detecta respostas `text/html` (exibindo erro claro em português) e verifica o espaço livre em disco via `statvfs` antes de iniciar o download.
- **Painel completo em português (100% offline):** barras de espaço livre em tempo real, navegador de arquivos do console, visualizador de `/data/flowdl/flowdl.log` e ajustes salvos no PS5.
- **Logo própria + catálogo oficial do Payload Manager NG (`payloads.json` + `payload_icons.json`):** ícone leve (`3,6 KB`, `256×256` RGBA) compatível com o cache do `pldmgr`.

## Observações

- Os downloads em andamento são salvos com a extensão `.flowpart` e renomeados automaticamente ao concluir.
- Use o painel somente em rede local confiável, pois ele não exige senha.
- Recomenda-se usar **Auto** ou **4–16 conexões** em pendrives/HDs externos USB mais simples, e até **64 conexões** em SSDs rápidos ou na memória interna (`/data`).
