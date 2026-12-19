# Revisão técnica: strings, indirect calls e anti-decompiler

Alvo: LLVM 21.1.8 / Android NDK r30 / AArch64  
Branch: `Archaic`

## Decisões

### Strings

O Archaic já usa ChaCha20 tableless por padrão, com AES-128-CTR como alternativa e XOR legado. Trocar ChaCha20 por AES-256, XChaCha20 ou ChaCha20-Poly1305 não cria, por si só, uma proteção maior contra quem controla o processo: o decryptor e o material necessário para recuperar a chave estão no próprio binário.

A melhoria implementada nesta etapa é de cobertura: o filtro padrão não trata todo caractere `%` como format string. Ele reconhece especificadores printf comuns, incluindo flags, width, precision, positional arguments e length modifiers. Assim, `100% complete` pode ser cifrada, enquanto `%s` fica preservada por padrão. `encfmt=1` permite cifrar também formatos.

A configuração de `strenc` é module-wide. Uma anotação que habilita `encfmt=1` afeta todas as strings elegíveis do módulo, não apenas as usadas pela função anotada.

### Indirect call

| Modo | Forma | Custo principal | Limite |
|---|---|---|---|
| `icall(mode=resolver,cache=1)` | ID -> resolver privado -> switch; cache atômico por destino | chamada auxiliar e load atômico por call site | referências dos destinos permanecem no switch |
| `icall(mode=resolver,cache=0)` | ID -> resolver -> switch | despacho em cada chamada | maior custo de runtime |
| `icall(mode=table)` | tabela de ponteiros codificados, decodificação no call site | load volátil, XOR e conversão de ponteiro | destinos e inicializador continuam recuperáveis |
| `adec.callTrampoline` | slot volátil local na stack | store/load extra por chamada | forma mais simples, sem proteção superior comprovada |
| `vcall` | tabela de dispatch com entradas decoy | mais memória e lógica | mais pesado; validar ABI/LTO |

Não foi adicionado um terceiro pass de indirect call: os modos existentes cobrem estratégias diferentes e não há evidência de uma alternativa melhor sem benchmarks AArch64 e inspeção do binário final. Imports externos continuam explícitos para preservar o comportamento do linker Android.

### Anti-decompiler AArch64

O ADec já possui backend AArch64. Os gadgets inserem palavras de dados que parecem instruções válidas e são saltadas por branch. Isso pode degradar CFG recovery e análise de dados, mas não impede disassembly. Também existem decoys com opaque predicates, indirect branch, call trampoline e alias confusion.

Não foi adicionado junk byte arbitrário nem instrução indefinida. O próximo ganho precisa vir de medir quais técnicas sobrevivem a `-O2`, LTO, linker Android, BTI/PAC e unwind, e não de aumentar o ruído sem comprovação.

## Validação pendente

Foram adicionados casos de regressão para:
- texto comum com percentagem ser cifrado por padrão;
- diretiva printf real permanecer preservada por padrão;
- `encfmt=1` cifrar também a diretiva printf.

Ainda é necessário executar os testes runtime, LLVM verifier e builds LLVM 21.1.8 / NDK r30 / AArch64. Nenhum build ou GitHub Actions foi executado nesta etapa.
