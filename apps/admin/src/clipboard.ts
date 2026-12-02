export async function copyText(value: string, field?: HTMLTextAreaElement | null) {
  try {
    if (navigator.clipboard?.writeText) {
      await navigator.clipboard.writeText(value);
      return true;
    }
  } catch {
    // On HTTP or after a clipboard permission denial, try copying a selection.
  }

  const previous = document.activeElement as HTMLElement | null;
  const input = field ?? document.createElement("textarea");
  if (!field) {
    input.value = value;
    input.readOnly = true;
    input.style.cssText = "position:fixed;inset:0 auto auto 0;opacity:0;pointer-events:none";
    document.body.append(input);
  }
  try {
    input.focus({ preventScroll: true });
    input.select();
    return document.execCommand("copy");
  } catch {
    return false;
  } finally {
    if (!field) {
      input.remove();
      previous?.focus({ preventScroll: true });
    }
  }
}
