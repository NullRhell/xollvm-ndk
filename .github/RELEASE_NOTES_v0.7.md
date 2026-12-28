# xOLLVM v0.7.0 — Endurecimento de defaults

**LLVM 21.1.8 · Android NDK r30 · compilada a partir da branch `Archaic`**

Esta release liga **por padrão** um conjunto de reforços de obfuscação que antes
eram opt-in. Todos preservam a semântica e foram verificados por equivalência de
runtime (saída obfuscada idêntica ao baseline não obfuscado) em `-O0` e `-O3` no
LLVM 21.1.8.

## Reforços agora ligados por padrão

- **`substitution`** — uma identidade runtime-opaca (zero derivado de carga
  volátil) é tecida nos dois operandos das substituições aritméticas, de modo
  que `instcombine`/reassociação não revertam a transformação.
- **`constenc` e famílias que reconstroem constantes** — a reconstrução passou a
  ser **não linear** (XOR-sobre-ADD com zero de runtime), eliminando o
  dobramento que, antes, reexpunha a constante literal no binário em `-O3`.
- **`flattening`** — `FakeTransitions` ligado: o dispatcher ganha transições
  falsas entre casos, aumentando o pseudocódigo e quebrando a reconstrução
  linear do grafo.
- **`mba`** — zeros de runtime **não lineares** `input-derived` (sem `alloca`
  que uma análise de value-set possa dobrar a 0) e o pool `SLE` (diversidade que
  derrota bancos de padrões; usa o fallback compilado `MBASlePool.inc`).
- **`fmerge`** — `launderSel`: os seletores de call-site passam a ser carregados
  de um global em vez de embutidos como constante no ponto de chamada, o que
  derrota a devirtualização estática do merge.

Para restaurar a saída byte-idêntica anterior: `mba(inputZero=0,sle=0)`,
`fmerge(launder=0)`.

> **Nota:** o endurecimento da VM (`keyedDispatch`/`superOps`) foi avaliado para
> 0.7 mas **mantido opt-in** — o conjunto de regressão do projeto assevera
> (gate `vm_no_keyeddisp`) que o VM default não usa esses modos. Ative por
> anotação: `vm(keyedDispatch=1,superOps=1)`.

## Verificação

Plugin construído a partir da `Archaic` com LLVM 21.1.8. Equivalência de runtime
(obfuscado == baseline) em `-O0` e `-O3`, com múltiplas entradas:

- **`mba`**: `add`/`sub`/`and`/`or`/`xor`/`poison_operand` + `complex_logic` — idênticos.
- **`fmerge`**: grupos `alpha`/`beta` — idênticos; super-função emitida e seletor
  carregado de global confirmados.
- **`substitution`/`constenc`/`flattening`/`bcf`** em `complex_logic` — idênticos.

## Não incluído nesta release

- **Watermarking** — a `Archaic` já traz o sistema completo (pass de módulo
  `ArchaicWatermark`, watermark por função e `utils/binary_watermark.py`
  pós-link). Nada mudou aqui.
- **Endurecimento do EncryptedPtrTable** e **correção do gate do `indbr`** — os
  passes indiretos da `Archaic` (`IndirectBranch`/`IndirectCall`/`IndirectGlobal`)
  têm arquitetura própria, sem `EncryptedPtrTable` compartilhado. Esses reforços
  serão portados de forma nativa, com verificação dedicada, numa iteração futura.

## Binários

- **Plugin carregável Linux x86_64** anexado a esta release (build a partir da
  `Archaic`, LLVM 21.1.8). Confira a integridade com `SHA256SUMS.txt`.
- **Toolchains completas** (Windows/Linux/macOS) e o **NDK r30** empacotado são
  gerados pelo workflow de build na `Archaic`, como nas builds anteriores.

## Compatibilidade e limitações

- A base LLVM é `llvmorg-21.1.8`; o Android NDK de referência é r30.
- `vm` não deve ser combinado com `flattening` ou `indbr` na mesma função.
- Toolchains host não são bibliotecas Android prontas. Compile e valide cada ABI
  (`arm64-v8a`, `armeabi-v7a`, `x86`, `x86_64`) separadamente.
- Ofuscação e watermark não substituem validação de segurança, proteção de
  segredos, assinatura de código ou controles no servidor.
