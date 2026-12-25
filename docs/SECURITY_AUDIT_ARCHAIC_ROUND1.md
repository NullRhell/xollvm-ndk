# xollvm-ndk — Auditoria da branch `Archaic`

Análise feita por 4 agentes em paralelo, cada um numa fatia do código: passes
de transformação core, família VMPass, cripto/encoding, e build/CI/config.
Todas as correções aplicadas foram conferidas lendo o código ao redor; a
correção de criptografia foi também verificada numericamente (200 mil casos
aleatórios). **Não foi possível compilar o projeto inteiro neste ambiente**
(precisa da árvore fonte completa do LLVM na versão exata do projeto, build
de várias horas) — rode o CI antes de mergear.

Branch criada localmente: `fix/security-audit-archaic` (a partir de
`origin/Archaic`). Patch em anexo: `xollvm-ndk-security-fixes.patch`
(aplicar com `git am xollvm-ndk-security-fixes.patch` dentro do repo, na
branch `Archaic`).

---

## ✅ Corrigido

### Crashes / miscompilação do compilador (mais graves)

1. **`VMPass_Impl.cpp`** — o widening `float`→`double` aplicava `FPExt` num
   *ponteiro* quando o endereço do alloca `float` escapava via um
   `StoreInst` que não armazenava *nele* (ex.: `float *p = &x;`), derrubando
   o compilador com um assert. Corrigido para só tratar como "store no
   slot" quando o operando-ponteiro do store é de fato o alloca.
2. **`VMPass_Emitter.cpp`** — uma chamada indireta (`call %fp()`) não era
   rejeitada e acabava entrando em `CalleeTab`; mais tarde,
   `buildCalleeGlobal()` faz `cast<Constant>(V)` sobre cada entrada e
   aborta. Agora chamadas indiretas são rejeitadas (des-virtualizadas) no
   próprio `emit()`.
3. **`VMPass_Emitter.cpp`** — o tamanho de elemento de um GEP maior que
   65535 bytes era silenciosamente limitado (`clamp`) a 0xFFFF para caber
   no stride de 16 bits, produzindo um deslocamento de byte **errado**
   (miscompilação silenciosa, não pega pelo verifier). Agora
   des-virtualiza em vez de truncar.
4. **`Utils.cpp`** — `Align(BW/8)` quebra (assert) para larguras de inteiro
   legais mas "ímpares" (i24/i40/i48/i56 → 3/5/6/7 bytes), pois `Align`
   exige potência de 2. Corrigido para arredondar para cima.
5. **`IndirectCall.cpp`** — `emitDecodeAtSite()` sempre desfazia o "split"
   de `K1`/`K2` com XOR por `KeySplit`, mas `buildTable()` só faz esse
   split para `Level < 3` (para `Level >= 3` as chaves são guardadas cruas).
   Como `emitDecodeAtSite()` também é o caminho de fallback quando
   `Level >= 3` mas `TS.Dispatch` é nulo, isso corrompia a chave e levava a
   chamada para o alvo errado. Corrigido para espelhar a mesma condição de
   `buildTable()`.

### Bugs de lógica/probabilidade

6. **`MBAObfuscation.cpp`** — `P -= 10` com `P` `unsigned`: quando `P < 10`
   dava *underflow* para ~4,29 bilhões, que o `clamp` seguinte saturava em
   100 — exatamente o oposto do que o código queria (reduzir MBA em
   funções grandes). Corrigido para saturar em 0.
7. **`MBAObfuscation.cpp`** — `prob += 10` podia passar de 100, fazendo o
   sorteio de probabilidade disparar sempre. Agora satura em 100.

### Robustez

8. **`AntiOptimizationShield.cpp`** — um alloca de pilha era criado no
   address space *do programa* da função, em vez do address space de
   alloca do alvo — IR inválido em alvos onde eles diferem (ex.: AMDGPU).
9. **`Flattening.cpp`** — `dumpStateTransitions()` (dump de debug)
   desreferenciava `BB->getTerminator()` sem o mesmo guard de nulo que o
   resto do arquivo já usa em outro lugar.

### Segurança

10. **`StringEncryption.cpp`** — o caminho de strings persistentes com
    cifra XOR guardava a chave de 1 byte **em claro** na tabela global e
    fingia "recuperá-la" com XOR por `0x5A` duas vezes seguidas — que é
    matematicamente a função identidade. Ou seja, a chave ficava
    literalmente ao lado do texto cifrado, apesar do comentário no código
    afirmar uma "codificação afim". Corrigido: a tabela agora guarda
    `Key*Mul mod 256` sob um multiplicador ímpar aleatório `Mul`, e o
    `Key` é recuperado via inverso modular de `Mul` (método de Newton mod
    2⁸, mesma técnica que o próprio projeto já usa para a máscara do
    ChaCha). Validado numericamente em 200 mil casos aleatórios.
11. **CI** — `10-build-reusable.yml` e `11-build-windows-ndk-r30.yml` (os
    dois workflows reutilizáveis chamados por *todo* build versionado) não
    tinham bloco `permissions:` próprio, então herdavam o que o chamador
    desse — na prática, um `GITHUB_TOKEN` com **escrita** rodando
    toolchains baixadas e actions de terceiros em jobs que só precisam
    ler. Adicionado `permissions: contents: read` no topo dos dois; só o
    job `publish` de cada workflow (que já se auto-restringe a
    `contents: write`) precisa de escrita.
12. **CI** — fixado `mozilla-actions/sccache-action@v0.0.6` no SHA do
    commit (confirmado contra um commit real de bump de dependência). As
    outras três actions de terceiros usadas nesses workflows
    (`softprops/action-gh-release@v2`, `ilammy/msvc-dev-cmd@v1`,
    `hendrikmuhs/ccache-action@v1.2`) **não** foram fixadas: não consegui
    confirmar o SHA atual de cada tag em uma fonte confiável nesta sessão,
    e um SHA errado quebraria o build silenciosamente — preferi deixar
    isso como tarefa manual (ver abaixo) a arriscar um valor inventado.
13. **CI** — trocado MD5 por SHA-256 nas checagens internas de
    consistência (binário `clang`/`clang++` construído vs. montado no
    toolchain NDK), nos workflows `11`, `22`, `23`, `24`, `25`.

---

## ⚠️ Encontrado, não corrigido aqui (ver justificativa)

- **`90-release-legacy-v2.yml`** — o release legado baixa binários do
  Windows de um **Google Drive pessoal**, e o `SHA256SUMS.txt` usado para
  "verificar" esses binários vem **do mesmo Google Drive** — ou seja,
  integridade zero: quem controla (ou compromete) essa conta do Drive pode
  trocar binário e checksum juntos e publicar como release oficial. A
  correção certa é commitar no repositório os hashes SHA-256 esperados
  (como já é feito para `pngs.tar.gz`) — mas isso exige os hashes reais dos
  binários atuais, que eu não tenho e não vou inventar. **Ação manual
  recomendada: você (ou quem gera esses binários) precisa calcular e
  commitar os SHA-256 reais.**
- **Pinagem de 3 actions restantes** (`softprops/action-gh-release@v2`,
  `ilammy/msvc-dev-cmd@v1`, `hendrikmuhs/ccache-action@v1.2`) — mesmo
  motivo acima. Rode `git ls-remote --tags https://github.com/<repo> <tag>`
  ou veja a aba de commits/tags no GitHub para pegar o SHA atual e trocar
  `@v2`/`@v1`/`@v1.2` por `@<sha> # v2` etc.
- **`VMPass_Handlers.cpp`** — o handler de `CALL` sempre lê 16 bytes de
  índice de argumento do bytecode, mesmo quando a chamada tem menos
  argumentos; perto do fim do buffer isso pode ler além do fim do global
  de bytecode (leitura fora dos limites em tempo de execução). Corrigir
  exige mudar o tamanho/padding do buffer de bytecode e do keystream AES
  em vários pontos — risco de quebrar sem conseguir compilar e testar aqui.
- **`VMPass_Verifier.cpp`** — a checagem de `OP_RET_INT` é mais frouxa que
  o banco de registradores que ela indexa (aceita um índice fora de faixa
  para o tipo de retorno usado). Correção exigiria propagar o tipo de
  retorno até o verifier.
- **`VMPass_Emitter.h`** (`vr()`/`pr()`/`fr()`) — fazem assert e, em
  release, UB, para um valor não rastreado (ex.: `ret i32 undef`).
- Várias chamadas a `std::stoi`/`std::stoul` no parsing de opções
  (`ObfuscationConfig.cpp`) não checam se a string foi totalmente
  consumida (aceitam lixo no final, ex. `"50x"` vira `50`); o impacto é
  baixo porque todas estão dentro de `try/catch` e os valores são
  validados depois.
- PRNG não-criptográfico e seed previsível em `-obf-deterministic`/
  `-obf-seed` — inerente a esse tipo de obfuscador com chave embutida, não
  é um bug, mas vale documentar que esses modos não servem para sigilo
  contra um atacante que já tem o binário.
- `ADec/*` deixa `gadgets=<caminho>` de anotações no código-fonte abrir
  qualquer arquivo que o compilador consiga ler (baixo risco, já que o
  código-fonte compilado já é confiável por definição nesse modelo de
  ameaça).

---

## Itens checados e sem problema

- CMake (`CMakeLists.txt`, `aes_stub/CMakeLists.txt`): sem `file(DOWNLOAD)`,
  sem shell/eval, caminhos tratados corretamente.
- `scripts/build-termux.sh`: `set -Eeuo pipefail`, variáveis entre aspas,
  `mktemp -d` com `trap` de limpeza, versão do LLVM fixada.
- `aes_bin2c.py`: Python3 puro, valida argumentos e arquivo vazio, sem
  injeção.
- Matemática de bloco/offset no `aes_stub.c` (CTR, ChaCha20): sem overflow
  nem off-by-one; nonces por string via FNV-64, sem reuso de keystream.
- `ObfuscationConfig.cpp` (parser de anotações): bounds-check em todos os
  índices, aspas/parênteses balanceados, regex linear (sem ReDoS).
- Nenhum workflow usa `pull_request_target`; nenhum segredo é ecoado em
  log.
