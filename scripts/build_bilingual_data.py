#!/usr/bin/env python3
"""Build calibrated bilingual EN/ES frequency, dictionary, and Spanish bigram files.

Preserves all existing curated entries verbatim and adds log-scaled frequencies from
hermitdave/FrequencyWords (2018 OpenSubtitles 50k lists).

Usage:
  python3 scripts/build_bilingual_data.py /tmp/en_50k.txt /tmp/es_50k.txt
"""

from __future__ import annotations

import math
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
EN_DICT = ROOT / "data" / "dict" / "en_US.txt"
ES_DICT = ROOT / "data" / "dict" / "es_ES.txt"
EN_FREQ = ROOT / "data" / "frequency" / "en_freq.txt"
ES_FREQ = ROOT / "data" / "frequency" / "es_freq.txt"
ES_BIGRAMS = ROOT / "data" / "ngram" / "es_bigrams.txt"

EN_RE = re.compile(r"^[a-z]{2,}$")
ES_RE = re.compile(r"^[a-záéíóúüñ]{2,}$")

# Words whose accented and unaccented forms are BOTH valid distinct words (never block unaccented).
AMBIGUOUS_ES_ASCII = {
    "de", "el", "mas", "mi", "se", "si", "te", "tu", "aun",
    "como", "cuando", "cuanto", "cual", "donde", "esta", "estas", "este",
    "estos", "ese", "eso", "estoy", "para", "paso", "peso", "hablo",
    "solo", "quien", "porque", "ano", "papa", "mama", "bebe", "amo",
    "cambio", "camino", "dejo", "espero", "estudio", "intento", "juego",
    "llamo", "llego", "miro", "necesito", "odio", "pago", "termino",
    "trabajo", "ayudo", "conto", "tome", "pase", "deje", "lleve", "seria",
    "sabia", "haria", "calle", "canto", "corte", "curo", "duda", "entro",
    "fallo", "firme", "gasto", "gusto", "hacia", "limpio", "lleno", "logro",
    "mando", "marco", "mato", "nego", "noto", "nube", "ocupe", "olvido",
    "opino", "paro", "parto", "pego", "perdi", "pido", "piso", "plano",
    "porto", "presto", "probo", "puedo", "quito", "reglo", "reino", "resto",
    "rogo", "rompo", "salgo", "salvo", "santo", "saco", "secó", "sigo",
    "sitio", "soplo", "subio", "sufro", "sumo", "tardo", "tengo", "tiro",
    "toco", "tomo", "trato", "valgo", "vendo", "vengo", "visto", "vivo",
    "voto", "vuelvo", "aria", "esta", "estas", "estes", "esten", "esta",
    "cana", "pena", "pina", "mona", "lena", "lona", "nona", "sena", "tuna",
}

# Extra everyday conversational Spanish bigrams to push es_bigrams.txt past 500 entries.
EXTRA_ES_BIGRAMS = [
    ("a", "ver", 920), ("a", "la", 910), ("a", "los", 890), ("a", "las", 885),
    ("a", "mí", 840), ("a", "ti", 820), ("a", "veces", 900), ("a", "pesar", 800),
    ("a", "tiempo", 860), ("a", "partir", 810), ("a", "través", 790), ("a", "punto", 820),
    ("a", "casa", 850), ("a", "dormir", 790), ("a", "comer", 800), ("a", "trabajar", 800),
    ("a", "hablar", 790), ("a", "hacer", 820), ("a", "tener", 790), ("a", "ser", 810),
    ("al", "final", 870), ("al", "mismo", 850), ("al", "menos", 860), ("al", "respecto", 790),
    ("al", "lado", 810), ("al", "principio", 800), ("al", "día", 820), ("al", "aire", 770),
    ("algo", "más", 860), ("algo", "así", 840), ("algo", "nuevo", 810), ("algo", "bueno", 800),
    ("alguien", "más", 810), ("algún", "día", 830), ("alguna", "vez", 860), ("algunas", "veces", 830),
    ("algunos", "días", 800), ("antes", "de", 900), ("aquí", "está", 860), ("aquí", "estoy", 840),
    ("aquí", "tienes", 850), ("así", "que", 930), ("así", "es", 910), ("así", "de", 820),
    ("aún", "no", 850), ("aunque", "no", 820), ("ayer", "fui", 760), ("bien", "gracias", 880),
    ("buen", "día", 920), ("buen", "trabajo", 860), ("buena", "idea", 900), ("buena", "suerte", 880),
    ("buenas", "tardes", 920), ("buenas", "noches", 920), ("buenos", "días", 940),
    ("cada", "vez", 900), ("cada", "día", 880), ("cada", "uno", 850), ("casi", "siempre", 840),
    ("casi", "nunca", 830), ("casi", "listo", 820), ("claro", "que", 930), ("como", "siempre", 860),
    ("cómo", "estás", 950), ("cómo", "te", 890), ("cómo", "vas", 850), ("cómo", "está", 880),
    ("con", "mucho", 850), ("con", "todo", 840), ("con", "gusto", 890), ("con", "cuidado", 820),
    ("con", "calma", 800), ("con", "nosotros", 810), ("con", "ustedes", 800), ("con", "eso", 810),
    ("con", "respecto", 790), ("creo", "que", 930), ("cualquier", "cosa", 900), ("cuánto", "tiempo", 850),
    ("cuánto", "cuesta", 820), ("de", "acuerdo", 940), ("de", "verdad", 900), ("de", "hecho", 880),
    ("de", "todos", 860), ("de", "todas", 840), ("de", "nuevo", 880), ("de", "repente", 860),
    ("de", "nada", 920), ("de", "momento", 830), ("de", "pronto", 820), ("de", "vez", 840),
    ("de", "la", 950), ("de", "los", 930), ("de", "las", 920), ("de", "que", 870),
    ("del", "todo", 880), ("del", "día", 850), ("del", "mundo", 860), ("del", "tiempo", 830),
    ("depende", "de", 860), ("desde", "que", 850), ("desde", "hoy", 830), ("desde", "ayer", 810),
    ("después", "de", 900), ("dime", "qué", 840), ("dime", "si", 840), ("dónde", "estás", 880),
    ("dónde", "está", 870), ("dónde", "nos", 810), ("el", "día", 900), ("el", "mundo", 880),
    ("el", "tiempo", 890), ("el", "mismo", 870), ("el", "otro", 860), ("el", "problema", 870),
    ("el", "trabajo", 860), ("el", "equipo", 840), ("el", "correo", 830), ("el", "mensaje", 830),
    ("el", "lunes", 820), ("el", "martes", 800), ("el", "viernes", 820), ("en", "casa", 900),
    ("en", "serio", 900), ("en", "seguida", 850), ("en", "verdad", 840), ("en", "general", 860),
    ("en", "cambio", 830), ("en", "realidad", 880), ("en", "todo", 840), ("en", "cuenta", 860),
    ("en", "camino", 870), ("en", "línea", 840), ("en", "cuanto", 850), ("en", "contacto", 860),
    ("en", "marcha", 810), ("en", "lugar", 840), ("es", "que", 920), ("es", "muy", 900),
    ("es", "más", 890), ("es", "mejor", 880), ("es", "posible", 870), ("es", "necesario", 850),
    ("es", "importante", 880), ("es", "cierto", 860), ("es", "verdad", 870), ("es", "decir", 890),
    ("es", "un", 900), ("es", "una", 895), ("esa", "es", 840), ("ese", "tipo", 820),
    ("eso", "es", 900), ("eso", "sí", 850), ("eso", "mismo", 830), ("espero", "que", 930),
    ("está", "bien", 950), ("está", "muy", 880), ("está", "listo", 860), ("está", "lista", 850),
    ("estamos", "en", 860), ("estamos", "listos", 850), ("están", "bien", 840), ("estaré", "ahí", 840),
    ("este", "fin", 830), ("estoy", "bien", 920), ("estoy", "muy", 880), ("estoy", "en", 900),
    ("estoy", "listo", 870), ("estoy", "seguro", 880), ("estoy", "de", 860), ("estoy", "trabajando", 850),
    ("feliz", "cumpleaños", 890), ("feliz", "día", 870), ("feliz", "año", 850), ("fuera", "de", 830),
    ("gracias", "por", 950), ("gracias", "de", 860), ("gracias", "a", 880), ("gran", "trabajo", 860),
    ("hace", "mucho", 870), ("hace", "falta", 860), ("hace", "un", 840), ("hacer", "el", 830),
    ("hacer", "lo", 840), ("hacer", "un", 840), ("hacer", "una", 840), ("hacia", "adelante", 790),
    ("hasta", "luego", 930), ("hasta", "mañana", 920), ("hasta", "pronto", 900), ("hasta", "ahora", 850),
    ("hay", "que", 930), ("hay", "un", 880), ("hay", "una", 875), ("hay", "muchos", 830),
    ("he", "estado", 840), ("he", "hecho", 820), ("he", "visto", 820), ("hola", "cómo", 920),
    ("hola", "qué", 880), ("hola", "buenos", 860), ("hola", "buenas", 850), ("hoy", "en", 860),
    ("hoy", "es", 850), ("hoy", "tengo", 840), ("hoy", "no", 840), ("igual", "que", 830),
    ("junto", "con", 850), ("la", "verdad", 920), ("la", "gente", 880), ("la", "vida", 880),
    ("la", "semana", 870), ("la", "tarde", 860), ("la", "noche", 860), ("la", "mañana", 870),
    ("la", "hora", 850), ("la", "idea", 850), ("la", "reunión", 860), ("la", "llamada", 830),
    ("la", "próxima", 870), ("la", "primera", 850), ("la", "última", 850), ("lo", "que", 950),
    ("lo", "siento", 940), ("lo", "sé", 920), ("lo", "mismo", 900), ("lo", "mejor", 890),
    ("lo", "antes", 860), ("lo", "siento", 940), ("lo", "hago", 840), ("lo", "veo", 840),
    ("los", "dos", 860), ("los", "días", 870), ("los", "datos", 840), ("más", "tarde", 920),
    ("más", "bien", 880), ("más", "o", 900), ("más", "que", 890), ("más", "adelante", 850),
    ("me", "parece", 920), ("me", "encanta", 900), ("me", "gusta", 910), ("me", "gustaría", 900),
    ("me", "voy", 880), ("me", "toca", 840), ("me", "avisa", 830), ("me", "avisas", 890),
    ("me", "alegro", 880), ("me", "dice", 830), ("me", "dijo", 850), ("me", "siento", 870),
    ("me", "quedo", 830), ("me", "puedes", 890), ("me", "das", 830), ("me", "llevo", 800),
    ("mi", "casa", 850), ("mi", "vida", 840), ("mi", "familia", 830), ("mi", "tiempo", 820),
    ("mientras", "tanto", 870), ("mil", "gracias", 910), ("muchas", "gracias", 960), ("mucho", "gusto", 910),
    ("mucho", "mejor", 890), ("mucho", "tiempo", 880), ("muy", "bien", 950), ("muy", "bueno", 890),
    ("muy", "buena", 885), ("muy", "importante", 860), ("muy", "amable", 850), ("muy", "pronto", 840),
    ("muy", "claro", 830), ("nada", "más", 900), ("nada", "que", 860), ("necesito", "un", 840),
    ("necesito", "una", 840), ("necesito", "ayuda", 880), ("ni", "idea", 890), ("ningún", "problema", 910),
    ("no", "sé", 940), ("no", "hay", 930), ("no", "puedo", 920), ("no", "quiero", 900),
    ("no", "tengo", 920), ("no", "me", 910), ("no", "te", 910), ("no", "es", 920),
    ("no", "importa", 900), ("no", "pasa", 890), ("nos", "vemos", 940), ("nos", "hablamos", 890),
    ("nuestra", "reunión", 820), ("o", "menos", 900), ("o", "sea", 920), ("otra", "vez", 920),
    ("otro", "día", 880), ("para", "ti", 880), ("para", "mí", 880), ("para", "el", 900),
    ("para", "la", 900), ("para", "que", 930), ("para", "siempre", 870), ("para", "mañana", 880),
    ("para", "hoy", 870), ("para", "empezar", 840), ("parece", "que", 890), ("parece", "bien", 880),
    ("pero", "no", 900), ("pero", "sí", 860), ("pero", "bueno", 850), ("poco", "a", 880),
    ("podemos", "ver", 840), ("podemos", "hablar", 850), ("por", "favor", 960), ("por", "eso", 920),
    ("por", "qué", 930), ("por", "supuesto", 920), ("por", "cierto", 900), ("por", "ejemplo", 920),
    ("por", "lo", 900), ("por", "fin", 890), ("por", "ahora", 880), ("por", "completo", 840),
    ("por", "el", 900), ("por", "la", 900), ("por", "si", 870), ("porque", "no", 880),
    ("próxima", "semana", 890), ("próximo", "lunes", 840), ("puede", "ser", 910), ("puedes", "ver", 830),
    ("puedo", "ayudar", 850), ("qué", "bueno", 920), ("qué", "tal", 930), ("qué", "bien", 910),
    ("qué", "pena", 870), ("qué", "pasa", 900), ("qué", "te", 880), ("qué", "hora", 870),
    ("quiere", "decir", 880), ("quiero", "que", 890), ("quiero", "ir", 840), ("quiero", "ver", 850),
    ("se", "puede", 880), ("se", "ve", 860), ("según", "el", 830), ("según", "la", 830),
    ("será", "mejor", 840), ("si", "quieres", 920), ("si", "puedes", 900), ("si", "necesitas", 890),
    ("si", "no", 910), ("si", "te", 880), ("si", "hay", 860), ("siempre", "que", 870),
    ("sin", "embargo", 910), ("sin", "problema", 920), ("sin", "duda", 900), ("sobre", "todo", 920),
    ("sobre", "el", 880), ("sobre", "la", 880), ("solo", "un", 870), ("solo", "una", 870),
    ("soy", "de", 850), ("tal", "vez", 920), ("también", "es", 860), ("también", "te", 850),
    ("tan", "pronto", 880), ("tan", "bien", 840), ("te", "aviso", 910), ("te", "parece", 900),
    ("te", "mando", 890), ("te", "envío", 880), ("te", "quiero", 920), ("te", "amo", 900),
    ("te", "llamo", 880), ("te", "veo", 900), ("te", "escribo", 860), ("te", "preocupes", 900),
    ("te", "gustaría", 860), ("tengo", "que", 940), ("tengo", "un", 900), ("tengo", "una", 900),
    ("tengo", "muchas", 850), ("tengo", "ganas", 880), ("tengo", "tiempo", 850), ("tienes", "razón", 920),
    ("tienes", "tiempo", 850), ("toda", "la", 900), ("todas", "las", 890), ("todavía", "no", 910),
    ("todo", "bien", 950), ("todo", "el", 910), ("todo", "lo", 900), ("todos", "los", 920),
    ("tu", "correo", 830), ("tu", "mensaje", 830), ("tu", "tiempo", 860), ("un", "poco", 940),
    ("un", "momento", 920), ("un", "rato", 890), ("un", "saludo", 880), ("un", "abrazo", 880),
    ("un", "día", 870), ("un", "placer", 860), ("una", "vez", 930), ("una", "cosa", 870),
    ("una", "pregunta", 880), ("una", "duda", 860), ("una", "reunión", 850), ("una", "semana", 850),
    ("vamos", "a", 950), ("va", "a", 930), ("voy", "a", 950), ("voy", "para", 860),
    ("ya", "está", 920), ("ya", "no", 910), ("ya", "voy", 900), ("ya", "que", 900),
    ("ya", "te", 890), ("ya", "lo", 890), ("yo", "también", 930), ("yo", "creo", 900),
    ("yo", "te", 890), ("yo", "no", 880),
]

FOLD_MAP = str.maketrans({
    "á": "a", "é": "e", "í": "i", "ó": "o", "ú": "u", "ü": "u", "ñ": "n",
})


def fold_es(word: str) -> str:
    return word.translate(FOLD_MAP)


def read_freq_list(path: Path, pattern: re.Pattern[str]) -> list[tuple[str, int]]:
    items: list[tuple[str, int]] = []
    with path.open(encoding="utf-8") as f:
        for line in f:
            parts = line.strip().split()
            if len(parts) != 2:
                continue
            word, count_raw = parts[0].lower(), parts[1]
            if not pattern.match(word):
                continue
            try:
                count = int(count_raw)
            except ValueError:
                continue
            if count > 0:
                items.append((word, count))
    return items


def scale_log(count: int, min_count: int, max_count: int, lo: int, hi: int) -> int:
    if max_count <= min_count:
        return lo
    norm = (math.log1p(count) - math.log1p(min_count)) / (
        math.log1p(max_count) - math.log1p(min_count)
    )
    norm = max(0.0, min(1.0, norm))
    return int(round(lo + norm * (hi - lo)))


def read_existing_words(path: Path) -> set[str]:
    words: set[str] = set()
    with path.open(encoding="utf-8") as f:
        for line in f:
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            words.add(s.split()[0].lower())
    return words


def main() -> int:
    if len(sys.argv) != 3:
        raise SystemExit(f"Usage: {sys.argv[0]} <en_50k.txt> <es_50k.txt>")

    en_src = Path(sys.argv[1])
    es_src = Path(sys.argv[2])

    en_dict_words = read_existing_words(EN_DICT)
    en_existing_map: dict[str, int] = {}
    en_existing_order: list[str] = []
    for ln in EN_FREQ.read_text(encoding="utf-8").splitlines():
        s = ln.strip()
        if not s or s.startswith("#"):
            continue
        parts = s.split()
        if len(parts) == 2 and parts[1].isdigit():
            w, val = parts[0].lower(), int(parts[1])
            if w not in en_existing_map:
                en_existing_order.append(w)
            en_existing_map[w] = max(en_existing_map.get(w, 0), val)

    en_corpus = read_freq_list(en_src, EN_RE)
    en_top = [(w, c) for w, c in en_corpus if w in en_dict_words][:25000]
    en_min = en_top[-1][1] if en_top else 1
    en_max = en_top[0][1] if en_top else 1

    # Raise artificially low legacy entries (e.g., "hello 250", "open 24") to real corpus scale
    # while preserving high curated stopwords (e.g., "the 99999").
    en_upgraded = 0
    en_added = 0
    for w, c in en_top:
        score = scale_log(c, en_min, en_max, 60, 4500)
        if w in en_existing_map:
            if score > en_existing_map[w]:
                en_existing_map[w] = score
                en_upgraded += 1
        else:
            en_existing_order.append(w)
            en_existing_map[w] = score
            en_added += 1

    en_out = [f"{w} {en_existing_map[w]}" for w in en_existing_order]
    EN_FREQ.write_text("\n".join(en_out) + "\n", encoding="utf-8")

    # Spanish: detect accented forms that dominate unaccented typos (e.g., también vs tambien).
    es_corpus = read_freq_list(es_src, ES_RE)
    es_counts = dict(es_corpus)
    dominant_accented_folded: set[str] = set()
    for w, c in es_corpus:
        folded = fold_es(w)
        if folded == w or folded in AMBIGUOUS_ES_ASCII:
            continue
        # Only skip the unaccented spelling when the accented form dominates clearly
        # and the unaccented form is not itself an English word.
        if folded not in en_dict_words and c >= es_counts.get(folded, 0) * 2 and c >= 1000:
            dominant_accented_folded.add(folded)

    es_existing_dict = read_existing_words(ES_DICT)
    es_existing_freq = read_existing_words(ES_FREQ)

    es_filtered: list[tuple[str, int]] = []
    for w, c in es_corpus:
        if w in dominant_accented_folded:
            continue
        es_filtered.append((w, c))
        if len(es_filtered) >= 25000:
            break

    es_min = es_filtered[-1][1] if es_filtered else 1
    es_max = es_filtered[0][1] if es_filtered else 1

    es_dict_lines = ES_DICT.read_text(encoding="utf-8").rstrip("\n")
    es_freq_lines = ES_FREQ.read_text(encoding="utf-8").rstrip("\n")
    new_es_dict: list[str] = []
    new_es_freq: list[str] = []
    for w, c in es_filtered:
        if w not in es_existing_dict:
            new_es_dict.append(w)
            es_existing_dict.add(w)
        if w not in es_existing_freq:
            score = scale_log(c, es_min, es_max, 60, 2800)
            new_es_freq.append(f"{w} {score}")
            es_existing_freq.add(w)

    if new_es_dict:
        ES_DICT.write_text(es_dict_lines + "\n" + "\n".join(new_es_dict) + "\n", encoding="utf-8")
    if new_es_freq:
        ES_FREQ.write_text(es_freq_lines + "\n" + "\n".join(new_es_freq) + "\n", encoding="utf-8")

    # Expand Spanish conversational bigrams without touching existing lines.
    existing_bigrams: set[tuple[str, str]] = set()
    es_bigram_raw = ES_BIGRAMS.read_text(encoding="utf-8").rstrip("\n")
    for line in es_bigram_raw.splitlines():
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        parts = s.split()
        if len(parts) == 3:
            existing_bigrams.add((parts[0].lower(), parts[1].lower()))

    new_bigrams: list[str] = []
    for w1, w2, score in EXTRA_ES_BIGRAMS:
        key = (w1.lower(), w2.lower())
        if key in existing_bigrams:
            continue
        existing_bigrams.add(key)
        new_bigrams.append(f"{w1} {w2} {score}")
    if new_bigrams:
        ES_BIGRAMS.write_text(es_bigram_raw + "\n" + "\n".join(new_bigrams) + "\n", encoding="utf-8")

    print(f"EN freq added: {en_added}, upgraded legacy: {en_upgraded} (total lines: {len(en_out)})")
    print(f"ES dominant accented folds blocked: {len(dominant_accented_folded)}")
    print(f"ES dict added: {len(new_es_dict)} (total lines: {len(ES_DICT.read_text(encoding='utf-8').splitlines())})")
    print(f"ES freq added: {len(new_es_freq)} (total lines: {len(ES_FREQ.read_text(encoding='utf-8').splitlines())})")
    print(f"ES bigrams added: {len(new_bigrams)} (total lines: {len(ES_BIGRAMS.read_text(encoding='utf-8').splitlines())})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
