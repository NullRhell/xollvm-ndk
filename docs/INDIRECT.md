# Passes indiretos — Archaic

`indbr`, `icall` e `indgv` são implementações independentes. Nenhum deles
inclui ou utiliza `EncryptedPtrTable`; não compartilham tabelas, pools de
ponteiros, resolvers ou inicializadores globais. Os três também não usam
`dlopen`/`dlsym`.

## indbr — branches indiretos

Transforma branches condicionais/incondicionais elegíveis em `indirectbr`.

1. Cada destino recebe uma célula `alloca i64` própria na entry block.
2. O endereço do destino é obtido por `blockaddress` e convertido para i64.
3. Um mask é derivado em runtime do endereço da célula XOR um salt por aresta.
4. A codificação do destino varia por site (`level`): XOR, rotate, afim ou
   multiplicador ímpar. `level>=2` mistura também uma máscara runtime.
5. O valor codificado é armazenado com `store volatile`.
6. O pass executa `load volatile`, decodifica e produz o endereço para `indirectbr`.

O salt literal não é a chave XOR final, mas isso é somente uma barreira modesta
à leitura estática: o IR contém a derivação completa e não constitui criptografia.

Elegibilidade e segurança:
- Requer ponteiros integrais de 64 bits no address space 0.
- Rejeita origem/destino em EH/funclet, terminadores EH explícitos, destinos
  terminados em `unreachable` e blocos sem nó na `DominatorTree`.
- Critical edges são divididas antes da conversão quando possível.
- Qualquer alteração de CFG invalida as análises: o pass retorna
  `PreservedAnalyses::none()`, inclusive quando uma divisão parcial não é seguida
  de conversão.
- Por padrão, branches dentro de loops são ignorados para reduzir custo em
  caminhos potencialmente quentes. `loops=include` permite incluí-los.
- `scope=module` não é suportado.

Exemplo: `indbr(prob=70,maxSites=16,loops=skip)`.

## icall — chamadas indiretas

Converte `CallInst` e `InvokeInst` diretas elegíveis em chamadas indiretas.
Agora aplica duas camadas independentes por callsite: **API Call Indirection**
e **icall target encoding**. Cada callsite possui duas células de endereço e
uma célula de chave, todas escalares privadas `i64`, sem arrays ou pools compartilhados.

Camada externa — API Call Indirection:

`outer_encoded = (ptrtoint(inner) - ptrtoint(outer)) + key_outer`

No callsite, uma leitura `volatile` da célula externa recupera o endereço
da célula interna.

Camada interna — icall:

`inner_encoded = (ptrtoint(target) - ptrtoint(inner)) + key_inner`

A chave de 64 bits do destino é guardada em uma terceira célula privada
constante, explicitamente colocada em `.rodata`. O callsite faz uma leitura
`volatile` dessa chave e a subtrai do valor codificado antes de reconstruir o
endereço do destino real. A chave e as três células são exclusivas do callsite.
Todas recebem metadata `obf.icall.cell`, que o `indgv` respeita.

A chave é pseudoaleatória e gerada pelo RNG de build/seed do pass para manter
builds reproduzíveis. Ela não é uma chave criptográfica secreta: qualquer
pessoa com o ELF pode recuperar a chave de `.rodata` e reconstruir o destino.
A mudança remove a chave como imediato da sequência de decode, mas não impede
análise estática ou dinâmica.

Elegibilidade e preservação:
- Requer integral pointers de 64 bits, address space 0 e target ELF; funções `naked` são ignoradas.
- Só transforma destinos com linkage local ou visibilidade ELF não-default.
  Símbolos default-visible/preemptíveis e imports continuam diretos. Portanto,
  esta camada dupla não esconde por si só imports como `dlclose` no dynsym/PLT.
- Ignora varargs, intrinsics, helpers gerados, chamadas já indiretas,
  `musttail`, `callbr` e inline assembly.
- Modifica somente o called operand do `CallBase`; o objeto original mantém
  calling convention, atributos de retorno/parâmetro (`sret`, `byval`,
  `signext`, `zeroext`), operand bundles, debug metadata e edges de
  normal/unwind de `invoke`.
- `external=include` não contorna as regras de PIC/interposição.
- Por padrão, ignora callsites dentro de loops. `loops=include` permite
  incluí-los.
- `maxSites=N` limita callsites por função; cada site agora cria três células escalares.
- Os parâmetros legados `mode`, `cache` e `scope` não selecionam backends.

A dupla indirection aumenta loads, relocations e pressão de registradores.
A expressão autorreferencial e a referência entre células precisam ser
validadas com o `lld` exato do NDK r30: IR verifier não comprova
`R_AARCH64_PREL64`, ausência de `TEXTREL`, `-z defs`, LTO ou runtime Android.
As chaves são recuperáveis por análise estática; não são criptografia.

## indgv — referências indiretas a globais

O pass substitui referências elegíveis por lookup em uma tabela embaralhada
com entradas decoy, índice ofuscado por MBA/afim e decodificação não-linear
variada por site (XOR, rotate, afim ou multiplicador ímpar módulo 2^64).

- `level=1`: tabela de ponteiros em tempo de compilação, decode leve por site.
- `level=2` (padrão quando `level` é omitido): tabela `i64` mascarada,
  preenchida por construtor `.init_array`.
- `level=3`: decode multiestágio e MBA mais forte no índice.
- `scope=function`: uma tabela por função.
- `scope=module`: uma tabela compartilhada no módulo.

Materialização:
- Referências diretas a `GlobalVariable` em instruções são substituídas por
  lookup na tabela com decode por site.
- `ConstantExpr` aninhadas e constantes agregadas (arrays, structs e vetores
  fixos) são percorridas e materializadas quando os opcodes e o ponto de
  inserção são suportados.
- PHI operands são resolvidos no predecessor correspondente, antes do
  terminador, para que o valor domine a aresta.
- A tabela é criada somente quando existe pelo menos uma referência que
  pode ser reescrita.

Limitações intencionais:
- Funções `naked`, TLS, address spaces não-zero, appending globals, metadata/seções especiais,
  globais pertencentes a outros passes e tipos não suportados permanecem diretos.
- Aliases e usos em initializers de outras globais são module-level e não são
  reescritos por este pass de função; referências através desses aliases podem
  permanecer diretas.
- EH/funclets, inline assembly, terminadores especiais e constant expressions
  com opcode não suportado permanecem diretos.
- Loads da tabela e da máscara runtime são `volatile`, para impedir que o
  otimizador reconstrua a referência direta.

Exemplo: `indgv(prob=80,maxSites=24)`.

## Opções compartilhadas

| Opção | Comportamento |
|---|---|
| `prob=0..100` | Probabilidade de seleção. |
| `maxSites=N` | Limite por função: branches/calls/globais conforme o pass. |
| `level=1` | Defaults: probabilidade 40, limite 16. |
| `level=2` | Defaults: probabilidade 70, limite 64. |
| `level=3` | Defaults: probabilidade 100, sem limite. |
| `loops=skip` | Padrão de `indbr` e `icall`: ignora blocos dentro de loops. |
| `loops=include` | Permite transformar candidatos dentro de loops. |
| `local=true` (`icall`) | Inclui destinos default-visible somente quando LLVM marca o símbolo como `dso_local`; não força símbolos preemptíveis/importados. |
| `scope=module` | Rejeitado por `indbr`; suportado por `indgv` (tabela compartilhada); ignorado por `icall`. |
| `mode` / `cache` | Deprecados em `indbr`/`indgv`: emitem aviso e não alteram o backend. |

## Validação necessária

### IR / verifier

```bash
opt -passes=obfuscation -S input.ll -o obf.ll -obf-seed=1 -obf-verbose
opt -passes=verify obf.ll -disable-output
opt -passes='default<O2>' obf.ll -S -o obf.o2.ll
opt -passes=verify obf.o2.ll -disable-output
```

### AArch64 ELF PIC / shared object

Use o clang e o lld fornecidos pelo NDK r30 (não um linker host genérico):

```bash
NDK_LLVM="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin"
"$NDK_LLVM/clang" --target=aarch64-linux-android24 -O0 -fPIC -c obf.ll -o obf.o
"$NDK_LLVM/clang" --target=aarch64-linux-android24 -shared obf.o \
  -Wl,-z,defs -Wl,-z,text -o libobf.so
"$NDK_LLVM/llvm-readelf" -rW libobf.so
"$NDK_LLVM/llvm-readelf" -dW libobf.so
"$NDK_LLVM/llvm-objdump" -dr libobf.so
```

Repetir com `-O2`, LTO e ThinLTO, e verificar ausência de `TEXTREL`,
relocações dinâmicas inesperadas e símbolos indefinidos. Para `icall`,
inspecionar as relocações relativas das duas células de endereço (esperadas como
`R_AARCH64_PREL64` ou equivalente suportado pelo lld da versão usada).

### Casos de regressão obrigatórios

- `indbr`: diamonds com PHI, critical edges, branches condicionais e
  incondicionais, blocos inalcançáveis, loops quentes, landingpad/catchpad/
  cleanuppad e destinos `unreachable`.
- `icall`: `call` e `invoke`; local/hidden/protected/default-visible;
  imports, COMDAT/linkonce_odr, LTO/ThinLTO; ABI com `sret`, `byval`,
  `signext`, `zeroext`, operand bundles e exceções C++.
- `indgv`: load/store de escalares e arrays, struct/array constants,
  GEP/bitcast/ptrtoint aninhados, PHIs com múltiplos predecessores,
  aliases, TLS, address spaces, atomic/volatile, inline asm e EH.
- Todos: comparar execução baseline e ofuscada; medir tamanho do ELF,
  número de relocations, custo por chamada/acesso e pressão de registradores.

Os smoke tests do pipeline não substituem esses testes de link e runtime no
dispositivo Android.
