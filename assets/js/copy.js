document.addEventListener("DOMContentLoaded", () => {
  if (!navigator.clipboard) return;
  for (const button of document.querySelectorAll(".copy")) {
    const label = button.querySelector("span");
    const command = button.closest(".command").querySelector("code");
    let timer;
    const show = (text, done) => {
      label.textContent = text;
      button.classList.toggle("done", done);
    };
    button.hidden = false;
    button.addEventListener("click", async () => {
      clearTimeout(timer);
      try {
        await navigator.clipboard.writeText(command.textContent);
        show("Copied", true);
      } catch {
        getSelection().selectAllChildren(command);
        show("Press Ctrl+C", false);
      }
      timer = setTimeout(() => show("Copy", false), 2000);
    });
  }
});
