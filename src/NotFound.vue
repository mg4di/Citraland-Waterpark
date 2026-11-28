<script setup>
import { onBeforeUnmount, onMounted } from 'vue';
import { useRouter } from 'vue-router';

const router = useRouter();
const originalTitle = document.title;

function goHome() {
  router.push('/');
}

onMounted(() => {
  document.title = 'Halaman tidak ditemukan · Citraland Waterpark';
});

onBeforeUnmount(() => {
  document.title = originalTitle;
});
</script>

<template>
  <div
    class="notfound-shell home-shell home-body relative flex min-h-screen flex-col overflow-hidden bg-ink text-white"
  >
    <!-- Backdrop -->
    <div aria-hidden="true" class="pointer-events-none absolute inset-0">
      <img
        src="/images/gallery-pirate-pool.webp"
        alt=""
        width="1200"
        height="800"
        fetchpriority="high"
        decoding="async"
        class="h-full w-full object-cover object-center opacity-25"
      />
      <div class="absolute inset-0 bg-gradient-to-r from-ink via-ink/90 to-ink/55"></div>
      <div class="absolute inset-0 bg-gradient-to-t from-ink via-ink/40 to-ink"></div>
      <div class="home-grain absolute inset-0"></div>

      <div
        class="absolute -right-28 -top-32 h-[420px] w-[420px] rounded-full border-[36px] border-white/[.06] animate-pulse-ring"
      ></div>
      <div
        class="absolute -bottom-48 left-[6%] h-[360px] w-[360px] rounded-full border-[24px] border-aqua/10 animate-pulse-ring"
        style="animation-delay: 1.6s"
      ></div>
      <span
        class="absolute left-[7%] top-[28%] hidden h-20 w-20 rounded-full border border-white/10 bg-white/[.02] animate-float lg:block"
      ></span>
      <span
        class="absolute right-[10%] bottom-[22%] hidden h-32 w-32 rounded-full border border-sun/15 animate-float-reverse lg:block"
        style="animation-delay: 0.8s"
      ></span>
    </div>

    <main class="relative z-10 flex flex-1 items-center justify-center px-5 py-16 lg:px-8 lg:py-24">
      <div class="mx-auto w-full max-w-3xl text-center">
        <h1 class="home-display animate-fade-in-up font-extrabold">
          <span
            class="nf-number text-[clamp(6.5rem,26vw,18rem)] leading-[.78] tracking-[-.06em] text-sun"
            role="img"
            aria-label="404"
          >
            <span class="nf-digit nf-digit--a" aria-hidden="true">4</span>
            <span class="nf-digit nf-digit--b" aria-hidden="true">0</span>
            <span class="nf-digit nf-digit--c" aria-hidden="true">4</span>
          </span>
          <span class="mt-5 block text-xl font-bold tracking-[-.01em] text-white sm:text-2xl"
            >Halaman tidak ditemukan</span
          >
        </h1>

        <button
          type="button"
          @click="goHome"
          class="home-focus-ink mt-10 inline-flex min-h-14 items-center justify-center gap-3 rounded-full bg-sun px-7 text-sm font-bold text-ink transition hover:bg-seafoam"
        >
          Kembali ke beranda
          <iconify-icon icon="lucide:arrow-up-right" class="text-lg"></iconify-icon>
        </button>
      </div>
    </main>
  </div>
</template>

<style scoped>
.notfound-shell :where(a, button):focus-visible {
  outline-color: #00bcd4;
}
.notfound-shell .home-focus-ink:focus-visible {
  outline-color: #0f172a;
}

.nf-number {
  display: flex;
  align-items: center;
  justify-content: center;
}

.nf-digit {
  display: inline-block;
  will-change: transform;
}

.nf-digit--a {
  animation: nf-float-a 5.4s ease-in-out infinite;
}

.nf-digit--b {
  animation: nf-float-b 4.8s ease-in-out 0.45s infinite;
}

.nf-digit--c {
  animation: nf-float-a 5.4s ease-in-out 0.9s infinite;
}

@keyframes nf-float-a {
  0%,
  100% {
    transform: translate3d(0, 0, 0);
  }
  50% {
    transform: translate3d(0, 16px, 0);
  }
}

@keyframes nf-float-b {
  0%,
  100% {
    transform: translate3d(0, 0, 0);
  }
  50% {
    transform: translate3d(0, 11px, 0);
  }
}

@media (prefers-reduced-motion: reduce) {
  .nf-digit {
    animation: none;
  }
}
</style>
