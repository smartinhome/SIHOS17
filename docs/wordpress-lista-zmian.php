/**
 * SIHOS17 – zakładka „Lista zmian” na stronie produktu WooCommerce.
 *
 * Wklej do wtyczki Code Snippets (bez linii z <?php). Dane bierze z pliku
 * docs/changelog.json w repo smartinhome/SIHOS17, który po każdym udanym
 * wydaniu uzupełnia GitHub Actions. Lista odświeża się co 3 godziny, a
 * LiteSpeed trzyma tę jedną stronę w cache też tylko 3 godziny (zamiast 7 dni),
 * więc nowa wersja pojawia się najpóźniej po ok. 6 godzinach. Gdy GitHub nie
 * odpowiada, pokazywana jest ostatnia pobrana wersja.
 * Natychmiastowe odświeżenie: będąc zalogowanym jako administrator, otwórz
 * stronę produktu z dopiskiem ?sih_zm_odswiez=1 na końcu adresu (pobiera
 * listę od nowa i czyści cache LiteSpeed tej strony).
 */

if ( ! defined( 'SIH_ZM_PRODUKT' ) ) {
	define( 'SIH_ZM_PRODUKT', 1678 );   // ID produktu „wMBus SIH Reader 1.7”
	define( 'SIH_ZM_URL', 'https://raw.githubusercontent.com/smartinhome/SIHOS17/main/docs/changelog.json' );
	define( 'SIH_ZM_DNI', 3 );          // ile ostatnich dni widać od razu
}

function sih_zm_dane() {
	if ( isset( $_GET['sih_zm_odswiez'] ) && current_user_can( 'manage_options' ) ) {
		delete_transient( 'sih_zm_dane' );
		do_action( 'litespeed_purge_post', SIH_ZM_PRODUKT ); // kopia dla gości też od nowa
	}
	$d = get_transient( 'sih_zm_dane' );
	if ( false !== $d ) {
		return $d;
	}
	$r = wp_remote_get( SIH_ZM_URL, array( 'timeout' => 5 ) );
	if ( ! is_wp_error( $r ) && 200 === (int) wp_remote_retrieve_response_code( $r ) ) {
		$j = json_decode( wp_remote_retrieve_body( $r ), true );
		if ( is_array( $j ) && ! empty( $j['wersje'] ) && is_array( $j['wersje'] ) ) {
			set_transient( 'sih_zm_dane', $j['wersje'], 3 * HOUR_IN_SECONDS );
			update_option( 'sih_zm_zapas', $j['wersje'], false );
			return $j['wersje'];
		}
	}
	// GitHub nie odpowiada: ostatnia dobra lista, ponowna próba za 15 minut.
	$z = get_option( 'sih_zm_zapas', array() );
	set_transient( 'sih_zm_dane', $z, 15 * MINUTE_IN_SECONDS );
	return $z;
}

function sih_zm_odmiana( $n ) {
	if ( 1 === $n ) {
		return 'wersja';
	}
	$a = $n % 10;
	$b = $n % 100;
	return ( $a >= 2 && $a <= 4 && ( $b < 12 || $b > 14 ) ) ? 'wersje' : 'wersji';
}

function sih_zm_data( $iso ) {
	$m = array( 1 => 'stycznia', 'lutego', 'marca', 'kwietnia', 'maja', 'czerwca', 'lipca',
		'sierpnia', 'września', 'października', 'listopada', 'grudnia' );
	$t = array( 'niedziela', 'poniedziałek', 'wtorek', 'środa', 'czwartek', 'piątek', 'sobota' );
	$d = DateTime::createFromFormat( '!Y-m-d', $iso );
	if ( ! $d ) {
		return array( $iso, '' );
	}
	return array( $d->format( 'j' ) . ' ' . $m[ (int) $d->format( 'n' ) ] . ' ' . $d->format( 'Y' ),
		$t[ (int) $d->format( 'w' ) ] );
}

function sih_zm_wiersz( $w, $kat, $najnowsza ) {
	$k   = isset( $w['kat'], $kat[ $w['kat'] ] ) ? $kat[ $w['kat'] ] : 'inne';
	$v   = (string) $w['v'];
	$num = preg_replace( '/^v\d+\.\d+\.\d+-/', '', $v );   // v1.0.0-beta451 -> beta451
	$h   = '<div class="sih-zm-r k-' . esc_attr( $k ) . '">';
	$h  .= '<span class="sih-zm-ver" title="' . esc_attr( $v ) . '">' . esc_html( $num ) . '</span>';
	$h  .= '<span class="sih-zm-tag">' . esc_html( $w['kat'] ?? '' ) . '</span>';
	$h  .= '<span class="sih-zm-tx">' . esc_html( $w['opis'] ?? '' ) . '</span>';
	if ( $najnowsza ) {
		$h .= '<span class="sih-zm-new">najnowsza</span>';
	}
	$h .= '<span class="sih-zm-tm">' . esc_html( ! empty( $w['godz'] ) ? $w['godz'] : '—' ) . '</span>';
	return $h . '</div>';
}

function sih_zm_zakladka() {
	// LiteSpeed: ta strona w cache 3 h zamiast 7 dni (bez LiteSpeed nic nie robi).
	do_action( 'litespeed_control_set_ttl', 3 * HOUR_IN_SECONDS );
	$lista = sih_zm_dane();
	if ( empty( $lista ) ) {
		echo '<p>Lista zmian jest chwilowo niedostępna.</p>';
		return;
	}
	$kat  = array( 'Nowość' => 'nowosc', 'Poprawka' => 'poprawka', 'Stabilność' => 'stabilnosc' );
	$licz = array( 'nowosc' => 0, 'poprawka' => 0, 'stabilnosc' => 0 );
	$dni  = array();
	foreach ( $lista as $w ) {
		if ( ! is_array( $w ) || empty( $w['v'] ) || empty( $w['data'] ) ) {
			continue;
		}
		if ( isset( $w['wydana'] ) && false === $w['wydana'] ) {
			continue;   // nieudana kompilacja - wersji nie było do pobrania
		}
		$dni[ (string) $w['data'] ][] = $w;
		if ( isset( $w['kat'], $kat[ $w['kat'] ] ) ) {
			$licz[ $kat[ $w['kat'] ] ]++;
		}
	}
	krsort( $dni );
	$wszystkie = array_sum( array_map( 'count', $dni ) );
	$pierwszy  = true;
	$nr        = 0;
	$starsze   = 0;
	$html_dni  = '';
	$html_old  = '';
	foreach ( $dni as $data => $wersje ) {
		usort( $wersje, function ( $a, $b ) {
			return strcmp( (string) ( $b['godz'] ?? '' ), (string) ( $a['godz'] ?? '' ) );
		} );
		list( $dzien, $tydz ) = sih_zm_data( $data );
		$n = count( $wersje );
		$h = '<div class="sih-zm-day' . ( 0 === $nr ? ' sih-zm-first' : '' ) . '"><div class="sih-zm-dh"><span class="sih-zm-node"></span><b>' . esc_html( $dzien ) . '</b>';
		$h .= '<span class="sih-zm-mu">' . esc_html( trim( $tydz . ' · ' . $n . ' ' . sih_zm_odmiana( $n ), ' ·' ) ) . '</span></div><div class="sih-zm-rows">';
		foreach ( $wersje as $w ) {
			$h .= sih_zm_wiersz( $w, $kat, $pierwszy );
			$pierwszy = false;
		}
		$h .= '</div></div>';
		if ( $nr < SIH_ZM_DNI ) {
			$html_dni .= $h;
		} else {
			$html_old .= $h;
			$starsze  += $n;
		}
		$nr++;
	}
	?>
<style>
/* Kolory przez zmienne: jasne domyslnie, ciemne gdy Blocksy ustawi
   data-color-mode="dark" (przelacznik motywu w naglowku strony). */
.sih-zm{--zm-tx:#18181b;--zm-mu:#71717a;--zm-sl:#a1a1aa;--zm-l:#e4e4e7;--zm-l2:#f0f0f2;--zm-bg:#fff;--zm-page:var(--theme-palette-color-7,#fff);--zm-chip:#f4f4f5;--zm-chip-tx:#3f3f46;--zm-ver:#f4f4f5;--zm-on:#18181b;--zm-on-tx:#fff;--zm-dot:#a1a1aa;
--zm-n:#0f8a43;--zm-nb:#e3f7eb;--zm-p:#0466c8;--zm-pb:#e4f0fd;--zm-s:#a8650a;--zm-sb:#fdf1dc;font-size:15px}
[data-color-mode*="dark"] .sih-zm{--zm-tx:#e6ebf0;--zm-mu:#8b98a6;--zm-sl:#66737f;--zm-l:#2c3946;--zm-l2:#26323d;--zm-bg:#212c36;--zm-chip:#212c36;--zm-chip-tx:#c9d2db;--zm-ver:#2a3642;--zm-on:#e6ebf0;--zm-on-tx:#141b22;--zm-dot:#66737f;
--zm-n:#3ddc84;--zm-nb:rgba(23,201,100,.15);--zm-p:#6cb2ff;--zm-pb:rgba(4,133,247,.18);--zm-s:#f5b54a;--zm-sb:rgba(245,165,36,.16)}
.sih-zm-lead{margin:0 0 16px;color:var(--zm-mu)}
.sih-zm-chips{display:flex;gap:8px;flex-wrap:wrap;margin:0 0 22px}
.sih-zm-fc{height:34px;padding:0 14px;border-radius:999px;border:1px solid var(--zm-l);background:var(--zm-chip);color:var(--zm-chip-tx);font:inherit;font-size:13px;line-height:1;cursor:pointer;display:inline-flex;align-items:center;gap:8px;text-transform:none;letter-spacing:0;min-height:0;box-shadow:none}
.sih-zm-fc i{font-style:normal;color:var(--zm-mu);font-size:12px}
.sih-zm-fc[aria-pressed=true]{background:var(--zm-on);border-color:var(--zm-on);color:var(--zm-on-tx)}
.sih-zm-fc[aria-pressed=true] i{color:inherit;opacity:.7}
.sih-zm-tl{position:relative;display:flex;flex-direction:column;gap:24px}
.sih-zm-tl:before{content:"";position:absolute;left:5px;top:10px;bottom:10px;width:2px;background:var(--zm-l)}
.sih-zm-day{position:relative;padding-left:28px}
.sih-zm-day[hidden]{display:none}
.sih-zm-dh{display:flex;align-items:baseline;flex-wrap:wrap;gap:4px 10px;margin-bottom:9px;position:relative}
.sih-zm-dh b{font-size:16px;color:var(--zm-tx)}
.sih-zm-mu{font-size:13px;color:var(--zm-mu)}
.sih-zm-node{position:absolute;left:-28px;top:5px;width:12px;height:12px;border-radius:50%;background:var(--zm-page);box-shadow:inset 0 0 0 2px var(--zm-dot)}
.sih-zm-first .sih-zm-node{background:#17c964;box-shadow:none}
.sih-zm-rows{border:1px solid var(--zm-l);border-radius:12px;overflow:hidden;background:var(--zm-bg);color:var(--zm-tx)}
.sih-zm-r{display:flex;align-items:center;gap:12px;padding:11px 14px;font-size:14px;border-top:1px solid var(--zm-l2)}
.sih-zm-r:first-child{border-top:0}
.sih-zm-r[hidden]{display:none}
.sih-zm-ver{font-family:ui-monospace,Consolas,monospace;font-size:12.5px;color:var(--zm-chip-tx);background:var(--zm-ver);border-radius:6px;padding:3px 8px;min-width:58px;text-align:center;flex-shrink:0}
.sih-zm-tag{font-size:11.5px;font-weight:600;border-radius:999px;padding:3px 9px;min-width:64px;text-align:center;flex-shrink:0}
.k-nowosc .sih-zm-tag{color:var(--zm-n);background:var(--zm-nb)}
.k-poprawka .sih-zm-tag{color:var(--zm-p);background:var(--zm-pb)}
.k-stabilnosc .sih-zm-tag{color:var(--zm-s);background:var(--zm-sb)}
.sih-zm-tx{flex:1;min-width:0;line-height:1.4}
.sih-zm-new{font-size:11.5px;font-weight:600;color:#fff;background:#17c964;border-radius:999px;padding:3px 9px;white-space:nowrap}
.sih-zm-tm{font-size:12px;color:var(--zm-sl);font-variant-numeric:tabular-nums;flex-shrink:0}
.sih-zm-wiecej{margin-top:24px}
.sih-zm-wiecej>summary{list-style:none;cursor:pointer;height:44px;border:1px solid var(--zm-l);border-radius:10px;display:flex;align-items:center;justify-content:center;font-weight:600;font-size:14px;color:var(--zm-tx);background:var(--zm-bg)}
.sih-zm-wiecej>summary::-webkit-details-marker{display:none}
.sih-zm-wiecej[open]>summary{display:none}
@media (max-width:640px){
.sih-zm-r{flex-wrap:wrap;gap:6px 8px}
.sih-zm-tx{order:9;flex-basis:100%}
.sih-zm-tm{margin-left:auto}
}
</style>
<div class="sih-zm" id="sih-zm">
<p class="sih-zm-lead">Zmiany w oprogramowaniu modułu, od najnowszych. Moduł aktualizuje się przez internet z poziomu panelu: System → Aktualizacje.</p>
<div class="sih-zm-chips" role="group" aria-label="Filtr listy zmian">
<button type="button" class="sih-zm-fc" data-f="all" aria-pressed="true">Wszystkie <i><?php echo (int) $wszystkie; ?></i></button>
<button type="button" class="sih-zm-fc" data-f="nowosc" aria-pressed="false">Nowości <i><?php echo (int) $licz['nowosc']; ?></i></button>
<button type="button" class="sih-zm-fc" data-f="poprawka" aria-pressed="false">Poprawki <i><?php echo (int) $licz['poprawka']; ?></i></button>
<button type="button" class="sih-zm-fc" data-f="stabilnosc" aria-pressed="false">Stabilność <i><?php echo (int) $licz['stabilnosc']; ?></i></button>
</div>
<div class="sih-zm-tl"><?php echo $html_dni; // phpcs:ignore -- zbudowane z esc_html/esc_attr ?></div>
<?php if ( '' !== $html_old ) : ?>
<details class="sih-zm-wiecej"><summary>Pokaż starsze (<?php echo (int) $starsze . ' ' . esc_html( sih_zm_odmiana( $starsze ) ); ?>)</summary>
<div class="sih-zm-tl"><?php echo $html_old; // phpcs:ignore ?></div>
</details>
<?php endif; ?>
</div>
<script>
(function () {
	var r = document.getElementById('sih-zm');
	if (!r) return;
	var bt = r.querySelectorAll('.sih-zm-fc');
	for (var i = 0; i < bt.length; i++) bt[i].addEventListener('click', function () {
		var f = this.getAttribute('data-f'), j;
		for (j = 0; j < bt.length; j++) bt[j].setAttribute('aria-pressed', bt[j] === this ? 'true' : 'false');
		var rows = r.querySelectorAll('.sih-zm-r');
		for (j = 0; j < rows.length; j++) rows[j].hidden = !(f === 'all' || rows[j].classList.contains('k-' + f));
		var days = r.querySelectorAll('.sih-zm-day');
		for (j = 0; j < days.length; j++) days[j].hidden = !days[j].querySelector('.sih-zm-r:not([hidden])');
		var m = r.querySelector('.sih-zm-wiecej');
		if (m && f !== 'all') m.open = true;
	});
})();
</script>
	<?php
}

add_filter( 'woocommerce_product_tabs', function ( $tabs ) {
	global $product;
	if ( ! is_a( $product, 'WC_Product' ) || (int) $product->get_id() !== SIH_ZM_PRODUKT ) {
		return $tabs;
	}
	$tabs['sih_lista_zmian'] = array(
		'title'    => 'Lista zmian',
		'priority' => 35,               // za „Opiniami” (30)
		'callback' => 'sih_zm_zakladka',
	);
	return $tabs;
}, 98 );
