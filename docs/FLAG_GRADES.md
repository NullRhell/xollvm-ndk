# Notas por flag/pass — xollvm-ndk (branch `fix/security-audit-archaic`)

**Atualizado após a 4ª rodada de auditoria.** Escala 1–10, baseada em: bugs reais
encontrados (severidade), se foram corrigidos, e o quão bem a validação de
flags resiste a entrada malformada/maliciosa. Nesta versão, **toda
implementação de pass relevante do projeto já foi lida linha a linha por pelo
menos um agente** — a lacuna de cobertura da versão anterior foi fechada.

## Controle de fluxo

| Flag | Nota | Situação |
|---|---|---|
| `flattening` | **8/10** | Implementação limpa. Config tinha bug de wraparound (valor negativo burlando validação) — corrigido. |
| `bcf` (BogusControlFlow) | **9/10** | Auditado a fundo nesta rodada. O desenho do predicado opaco foi verificado como **não depender de ser uma tautologia** — os dois ramos (clone gêmeo / loop bogus) são provadamente preservadores de semântica por construção, o que é mais robusto que um BCF típico. Nenhum bug encontrado. |
| `split` (SplitBasicBlock) | **8/10** | Auditado. 1 bug LOW (contador de posição podia dessincronizar numa iteração pulada) — não explorável hoje, corrigido defensivamente. |
| `fpart` (FunctionPartitioning) | 7/10 | 1 bug MEDIUM (não-determinismo via ponteiro cru) corrigido em rodada anterior. |
| `foutline` / `func_outline` | 8/10 | Auditado, nenhum bug. |
| `bogusfuncs` | 6/10 | Teve 1 bug **CRITICAL** real (já corrigido) — nota reflete a gravidade histórica. |
| `fw` (FunctionWrapper) | 8/10 | 1 bug LOW corrigido. |
| `watermark` (ArchaicWatermark) | 8/10 | Só achado cosmético. |
| `semdiff` (SemanticDiffusion) | **9/10** | Auditado a fundo. A reescrita de comparações (EQ/NE e predicados ordenados) foi **verificada algebricamente** como preservando semântica em todos os casos. Nenhum bug. |

## Ofuscação de dados/constantes

| Flag | Nota | Situação |
|---|---|---|
| `strenc` (StringEncryption) | 7/10 | Bug **CRITICAL** de criptografia (chave "recuperada" por um no-op matemático) corrigido. |
| `constenc` (ConstantEncryption) | **9/10** | Auditado a fundo nesta rodada: as 4 formas de criptografia de constante foram **traçadas algebricamente e confirmadas genuinamente invertíveis** (não é o mesmo bug do strenc). Parsing de flags também já era sólido. Nenhum bug. |
| `rodatasplit` | 6/10 | 2 bugs (HIGH/LOW) corrigidos. |
| `varsplit` | 7/10 | Auditado, sem bug próprio. |
| `stackobf` | 6/10 | 1 bug HIGH (alinhamento de arena) corrigido. |
| `mba` (MBAObfuscation) | **8/10** | Implementação teve 2 bugs corrigidos na 1ª rodada. **Correção nesta rodada**: o parsing de flags (`MBAConfig`) foi reexaminado e na verdade é o **mais rigoroso de todo o projeto** (allow-list explícita de parâmetros, rejeição de alias conflitante, parsing limitado e com checagem de overflow) — nota anterior estava equivocada ao dizer que faltava rigor. |
| `cmpobf`, `structaccess`, `aliasaccess`, `bbdup`, `exportstub` | 7/10 | Auditados (grupo 1), sem bug relatado. |

## Chamadas indiretas / virtualização

| Flag | Nota | Situação |
|---|---|---|
| `icall` (IndirectCall) | 7/10 | 1 bug MEDIUM corrigido em rodada anterior. |
| `indbr` (IndirectBranch) | **9/10** | Auditado a fundo nesta rodada: contagem/tamanho de tabelas, simetria encode/decode de chave e determinismo por site, tudo verificado. Nenhum bug. |
| `vcall` (VirtualCall) | **9/10** | Auditado a fundo nesta rodada: clamps de decoy, construção de tabela, simetria de chave dividida — tudo verificado matematicamente. Nenhum bug. |
| `iglobal` (IndirectGlobal) | **7/10** | Auditado nesta rodada: 1 bug MEDIUM (truque "anti-fold" que o otimizador colapsa para zero, anulando o endurecimento pretendido) — corrigido. |
| `vm` (VMPass) | **7/10** | **O maior ponto de atenção histórico, agora com cobertura completa.** Nesta rodada achamos e corrigimos o **bug mais sério de toda a auditoria** (HIGH): o handler de CALL usava um índice decodificado do bytecode sem nenhum limite para indexar a tabela de funções-alvo — com bytecode corrompido isso podia terminar numa chamada indireta por ponteiro de lixo. Corrigido estendendo a ABI da engine compartilhada (novo parâmetro `callee_count` + clamp). O verifier também ganhou uma checagem que faltava. Os arquivos irmãos (`VMPass_Nested/Harden/AntiDebug/Decoys`) foram auditados e **não tinham nenhum bug**. A nota não é maior porque esta continua sendo, de longe, a área com histórico de mais bugs reais em todas as 4 rodadas — mas agora é também a mais extensivamente verificada. |

## Endurecimento / anti-análise

| Flag | Nota | Situação |
|---|---|---|
| `shield` (AntiOptimizationShield) | 7/10 | 2 bugs corrigidos em rodadas anteriores (incl. `validate()` nunca chamado). |
| `adec` (AntiDecompiler) | **8/10** | Auditado a fundo nesta rodada: cada técnica (fake loop, gadgets asm, poluição de stack, rdtsc, etc.) foi verificada como **provadamente livre de efeito colateral real**. 1 bug LOW (overflow num percentual de orçamento, flag global separada) corrigido. |
| `fmerge` (FunctionMerging) | **7/10** | Auditado a fundo nesta rodada: 1 bug MEDIUM (uma função de classificação tratava incorretamente um `GlobalAlias` sem mais usos como "seguro para ignorar", podendo pular a criação de um thunk necessário) — corrigido. Resto (reescrita de call sites, clonagem, erase) verificado sólido. |

## Infra / pipeline

| Item | Nota | Situação |
|---|---|---|
| Parsing de anotações (`ObfuscationConfig.cpp`) | 8/10 | 9 bugs de validação (incl. o wraparound do `flattening`/`shield`) corrigidos ao longo de 2 rodadas dedicadas a isso. |
| Montagem do pipeline (`ObfuscationPipeline.cpp`, `Obfuscator.h`) | 7/10 | 3 bugs corrigidos (ordem do seed-manifest, SSA repair em código morto, bookkeeping de "alterado"). |
| CI (`.github/workflows/*.yml`) | 7/10 | Hardening de supply-chain aplicado; 3 actions de terceiros ficaram documentadas, não pinadas, por falta de confirmação segura do SHA. |

---

## O que mudou desde a última nota

Praticamente tudo. A rodada anterior tinha **8 passes nunca auditados na implementação** (`bcf`, `split`, `semdiff`, `fmerge`, `vcall`, `indbr`, `iglobal`, `adec`, `constenc`) e metade dos arquivos da VM sem leitura linha a linha. Essa rodada fechou os dois: 6 agentes em paralelo cobriram tudo que faltava, e 4 bugs reais novos foram achados e corrigidos (1 HIGH, 3 MEDIUM) além de 2 LOW.

**O que ainda falta para subir mais a nota geral:**
1. Nada foi compilado nem testado em runtime — todas as correções foram verificadas por leitura cuidadosa + scripts Python para a matemática, nunca por um compilador de verdade (não há toolchain LLVM 21.1.8 disponível neste ambiente). Isso é o teto real da confiança possível aqui.
2. A mudança de ABI da engine compartilhada da VM (novo parâmetro `callee_count`) é a mudança de maior risco estrutural desta rodada — mereceria passar pelo CI e, idealmente, por uma revisão humana antes do merge.
3. 3 GitHub Actions de terceiros continuam sem pin por SHA (documentado, não corrigido, por falta de confirmação segura do valor).
