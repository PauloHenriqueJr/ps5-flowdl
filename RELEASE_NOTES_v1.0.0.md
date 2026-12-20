Primeira versão estável do **FlowDL** para PlayStation 5 desbloqueado!

## Como usar

1. Encerre qualquer versão de teste anterior antes de atualizar.
2. Instale pelo **Payload Manager NG** usando a fonte oficial (`https://raw.githubusercontent.com/PauloHenriqueJr/ps5-flowdl/main/payloads.json`) ou execute `FlowDL_v1.0.0.elf` manualmente.
3. Ao iniciar, o FlowDL registra/atualiza automaticamente o atalho **FlowDL** (`FLWD00001`) na aba **Mídia** do PS5 e exibe uma notificação com o endereço do painel.
4. Abra o painel pela aba **Mídia** na TV ou escaneie o **QR Code** no celular em `http://<IP-do-PS5>:8135/`.

## Novidades da v1.0.0

- **Motor HTTP/HTTPS estável (`libSceHttp`) com até 64 conexões keep-alive:** carrega 121 certificados raiz Mozilla embutidos e utiliza buffers de recepção de `512 KB` e stacks de `512 KB` para downloads estáveis em alta velocidade.
- **Janela deslizante sequencial (2 MB) para SSD interno e USB/exFAT:** grava os dados rigorosamente em ordem do início ao fim do arquivo, evitando travamentos em discos externos exFAT e sem precisar duplicar espaço em disco — validado em downloads acima de 126 GB com 64 conexões simultâneas.
- **Progresso em tempo real e controle instantâneo:** bytes recebidos, velocidade (`MB/s`), ETA e conexões ativas desde o primeiro byte, com pausa, retomada segura (`FWDLWIN1`) e cancelamento imediato.
- **Captura automática de links em páginas HTML:** faz snapshot completo da memória do navegador antes de abrir a página de hoster na TV, captura o link direto real após clicar em *Download*, volta automaticamente ao painel e inicia o download.
- **Suporte opcional a Debrid:** integração com **Real-Debrid**, **TorBox**, **AllDebrid** e **Premiumize** (somente quando o checkbox *Usar Debrid neste download* estiver marcado), com mensagens claras em português e botão **Baixar sem Debrid** em caso de recusa por tamanho ou hoster.
- **Painel nativo e responsivo (PS5 e celular):** 100% ES5 e offline, com QR Code SVG embutido, cards de armazenamento ordenados por espaço livre, chips dinâmicos em todas as abas, aviso automático caso `/mnt/usb0` e `/mnt/usb1` sejam invertidos ao reiniciar, navegador de arquivos e logs ao vivo.
- **Atalho na aba Mídia (`FLWD00001`) e ícone próprio:** logo compacto RGBA integrado ao catálogo oficial do Payload Manager NG (`payloads.json` + `payload_icons.json`).
- **Substituição segura de instância:** encerra apenas instâncias anteriores do próprio FlowDL via flag `/data/flowdl/stop` e verificação de nome do processo, sem travar PIDs.

## Observações

- As chaves de API de Debrid ficam salvas localmente em `/data/flowdl/debrid.json` e nunca são exibidas de volta no painel nem registradas nos logs.
- Utilize o painel apenas em rede local confiável, pois ele não exige senha.
- Compatível com firmware 13.60 (testado em hardware real com SSD interno e SSD externo USB).
