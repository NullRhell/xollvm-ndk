# xOLLVM — LLVM 21.1.8 e Android NDK r30

O **xOLLVM** é uma extensão de obfuscação do LLVM para aplicações C/C++, mantida neste repositório com foco no Android NDK r30. A linha de desenvolvimento atual está na branch **[Archaic](https://github.com/YanRhell/xollvm-ndk/tree/Archaic)**.

O projeto inclui proteção de constantes, substituição de instruções, transformação de fluxo de controle, criptografia de strings, chamadas e endereços indiretos, virtualização de funções e particionamento de loops por função.

> **Versão de referência:** LLVM/Clang 21.1.8. O CI valida o build do plugin Linux com LLVM 21.1.8. O workflow separado constrói o toolchain Windows para uso com NDK r30. Isso não significa que todas as ABIs Android ou combinações de passes foram validadas em cada commit.

## Comece por aqui

| Objetivo | Documento |
|---|---|
| Instalar e usar no Android Studio | Este README |
| Entender anotações, flags e parâmetros | [Guia do usuário](docs/USER.md) |
| Compilar o plugin LLVM 21.1.8 ou o toolchain Windows/NDK | [Guia de compilação](docs/BUILD.md) |
| Escolher perfil e selecionar funções | [Perfis de compilação](docs/PERFIS.md) |
| Configurar o Function Partitioning | [Function Partitioning](docs/FUNCTION_PARTITIONING.md) |
| Conhecer os testes e validações | [Suíte de testes](docs/TESTS.md) |
| Entender a arquitetura interna | [Documentação técnica](docs/README.md) |
| Consultar achados e limitações | [Auditoria técnica](docs/PHASE1_AUDIT.md) |

## Recursos disponíveis

| Recurso | ID | Descrição |
|---|---|---|
| Proteção de constantes | constenc | Substitui constantes numéricas elegíveis por materializações em runtime. |
| Substituição de instruções | substitution | Reescreve operações suportadas por sequências equivalentes. |
| Mixed Boolean-Arithmetic | mba | Transforma expressões aritméticas em identidades MBA equivalentes. |
| Divisão de blocos básicos | split | Divide blocos básicos; não cria funções novas. |
| Particionamento de funções | fpart | Extrai um loop natural elegível para uma função auxiliar. |
| Bogus control flow | bcf | Adiciona fluxo de controle falso baseado em predicados. |
| Flattening | flattening | Reestrutura o fluxo de controle em torno de um dispatcher. |
| Semantic diffusion | sdiff | Insere operações de mascaramento com slots voláteis. |
| Criptografia de strings | strenc | Criptografa strings literais elegíveis no módulo. |
| Virtual calls | vcall | Converte chamadas diretas elegíveis em chamadas por tabela. |
| Chamadas indiretas | icall | Oculta destinos de chamadas por tabela de ponteiros. |
| Branches indiretos | indbr | Reestrutura branches elegíveis com indirectbr. |
| Globais indiretas | indgv | Indireciona acessos a globais por uma tabela de endereços. |
| Virtualização | vm | Converte funções elegíveis em bytecode executado por uma VM. |
| Anti-decompiler | adec | Aplica técnicas auxiliares para dificultar análise estática. |
| Anti-optimization shield | shield | Insere barreiras e identidades para dificultar simplificações. |
| Mesclagem de funções | fmerge | Agrupa funções compatíveis em super-funções; é um passe de módulo. |

Os identificadores e aliases aceitos ficam centralizados em include/llvm/Transforms/Obfuscator/PassIds.h.

## Instalação no Android Studio

Use uma cópia separada do NDK r30. O workflow Windows gera o compilador xOLLVM integrado por extensão estática. Preserve o NDK original antes de substituir qualquer arquivo.

1. Abra [Actions](https://github.com/YanRhell/xollvm-ndk/actions/workflows/build-llvm21-win-ndk.yml) e execute o workflow Windows/NDK na branch desejada.
2. Baixe o artefato da execução concluída.
3. Extraia os arquivos para uma cópia do NDK r30.
4. Configure o projeto para usar essa cópia.
5. Limpe a pasta .cxx antes da primeira recompilação.

Exemplo em app/build.gradle.kts:

~~~kotlin
android {
    ndkPath = "C:/ndk/xollvm-ndk-r30/android-ndk-r30"
}
~~~

Exemplo no CMakeLists.txt:

~~~cmake
target_compile_options(minha_lib PRIVATE
    "SHELL:-mllvm -enable-obfuscation"
    "SHELL:-mllvm -obf-default=constenc(prob=50),substitution(loop=1)"
)
~~~

No CMake do Android Studio, use um par SHELL:-mllvm <opção> por argumento do LLVM para evitar que o CMake consolide argumentos -mllvm repetidos.

### Aplicar a política somente a algumas funções

O filtro -obf-include usa nomes de ligação exatos e restringe apenas -obf-default:

~~~cmake
target_compile_options(minha_lib PRIVATE
    "SHELL:-mllvm -enable-obfuscation"
    "SHELL:-mllvm -obf-default=constenc(prob=60),fpart(minBlocks=2,minInsts=8)"
    "SHELL:-mllvm -obf-include=calcular_token,validar_assinatura"
)
~~~

Em C++, nomes de ligação normalmente são mangled. Para nomes simples, declare as funções como extern "C" ou use os nomes de ligação exatos.

### Anotação individual

~~~cpp
#define OBF(spec) __attribute__((annotate("obf: " spec)))

OBF("constenc(prob=70),substitution(loop=1),fpart(minBlocks=2,minInsts=8)")
int calcular_token(int limite) {
    int total = 0;
    for (int i = 0; i < limite; ++i)
        total += (i * 3) ^ 7;
    return total;
}
~~~

A anotação é aplicada somente à função declarada. Para os critérios de elegibilidade do fpart, consulte o [guia específico](docs/FUNCTION_PARTITIONING.md).

## Perfis prontos

O arquivo profiles/compilation-profiles.json define quatro níveis:

- fast: menor custo e menor crescimento de código;
- balanced: equilíbrio entre custo e proteção, inclui fpart;
- hardened: mais transformações e limites mais altos, inclui fpart;
- vm-diverse: VM diversificada para uma seleção pequena de funções.

O seletor utils/obf_profile.py lê métricas JSONL de opt -passes=obf-metrics e gera argumentos para -obf-default e -obf-include. Consulte [Perfis de compilação](docs/PERFIS.md).

## Compilar e validar

**Plugin Linux LLVM 21.1.8:** o CI configura o CMake e compila o alvo Obfuscator. Os comandos estão em [docs/BUILD.md](docs/BUILD.md).

**Windows com Android NDK r30:** o workflow [build-llvm21-win-ndk.yml](.github/workflows/build-llvm21-win-ndk.yml) gera o toolchain integrado para Windows. Consulte os artefatos e logs na aba [Actions](https://github.com/YanRhell/xollvm-ndk/actions).

**Testes:** o workflow [validate-harness.yml](.github/workflows/validate-harness.yml) verifica o harness Python, o seletor de perfis, o build LLVM 21.1.8, a seleção por nome e o smoke test do fpart. Um smoke test não substitui testes diferenciais, sanitizers, benchmarks e uma matriz completa de ABIs.

## Limitações importantes

- Obfuscação aumenta o custo de engenharia reversa, mas não é uma fronteira de segurança. Não embuta segredos de servidor em aplicativos.
- split divide blocos básicos; fpart é um passe diferente, que extrai um loop natural elegível para uma função auxiliar.
- fpart ainda não cobre regiões arbitrárias, EH, funções variádicas, musttail, callbr, indirectbr nem loops com alloca dentro da região.
- vm, flattening e indbr têm conflitos de pipeline documentados; não combine passes incompatíveis na mesma função.
- Compatibilidade de LLVM, arquitetura, ABI e comportamento em runtime precisa ser validada no alvo real da aplicação.

## Licença e origem

Consulte [LICENSE](LICENSE). Preserve os avisos de licença dos componentes derivados do LLVM e de terceiros.
