Correção de compatibilidade de símbolos nativos do **FlowDL** no PlayStation 5 (firmware 13.60).

## Como usar

1. Atualize pelo **Payload Manager NG** usando a fonte oficial (`https://raw.githubusercontent.com/PauloHenriqueJr/ps5-flowdl/main/payloads.json`) ou execute `FlowDL_v1.1.2.elf` manualmente.
2. Ao iniciar, o FlowDL grava `/data/flowdl/boot.txt` e `/data/flowdl/flowdl.log`, registra o atalho **FlowDL (`FLWD00001`)** na aba **Mídia** e abre o painel em `http://<IP-do-PS5>:8135/`.

## Novidades da v1.1.2

- **Compatibilidade total de símbolos no PS5 FW 13.60:**
  - Substituído `statvfs` por `statfs` (`sys/mount.h`).
  - Substituídos `__inet_pton`/`__inet_ntoa` por manipulação direta de endereço IPv4.
  - Substituído `pwrite` por `lseek` + `write` sob mutex serializado.
  - Substituído `sceAppInstUtilAppInstallTitleDir` por `sceAppInstUtilAppInstallAll` + `sceAppInstUtilTerminate` (mesma API usada pelo **SaveHarbor**).
- **Diagnóstico imediato de inicialização:** cria `/data/flowdl/boot.txt` na primeira linha de `main()` para confirmar carregamento mesmo em depuração.

## Observações

- Mantém 100% de compatibilidade com `/data/flowdl/queue.json`, `/data/flowdl/settings.json` e o atalho `FLWD00001`.
- Use o painel somente em rede local confiável, pois ele não exige senha.
