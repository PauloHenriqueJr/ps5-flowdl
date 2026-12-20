Correção crítica de inicialização do **FlowDL** no PlayStation 5 (firmware 13.60)!

## Como usar

1. Atualize pelo **Payload Manager NG** usando a fonte oficial (`https://raw.githubusercontent.com/PauloHenriqueJr/ps5-flowdl/main/payloads.json`) ou execute `FlowDL_v1.1.1.elf` manualmente.
2. Ao iniciar, o FlowDL cria `/data/flowdl/flowdl.log`, registra o atalho **FlowDL (`FLWD00001`)** na aba **Mídia** e abre o painel em `http://<IP-do-PS5>:8135/`.

## Novidades da v1.1.1

- **Correção crítica de carregamento no PS5 (`libSceHttp2.sprx`):** substituída a dependência `libSceHttp.sprx` por **`libSceHttp2.sprx`** (mesma pilha HTTP/HTTPS usada pelo **SaveHarbor** no firmware 13.60), corrigindo o abort antes de `main()` que impedia a criação de `/data/flowdl/` e a subida da porta `8135`.
- **Pilha HTTP/2 + HTTP/1.1 mais leve e rápida:** remove o handle intermediário de conexão (`sceHttp2CreateRequestWithURL` direto no template), mantendo suporte a **até 64 conexões**, pausa/cancelamento instantâneo (`sceHttp2AbortRequest`) e retomada exata por segmento.

## Observações

- Mantém 100% de compatibilidade com `/data/flowdl/queue.json`, `/data/flowdl/settings.json` e o atalho `FLWD00001`.
- Use o painel somente em rede local confiável, pois ele não exige senha.
