/* Time zone picker helpers (#371), shared by Device settings and the setup wizard.
   window.LE_TIMEZONES (timezones.js) maps IANA names to the POSIX TZ strings the device stores. */
(function(){
  const table=()=>Array.isArray(window.LE_TIMEZONES)?window.LE_TIMEZONES:[];
  const escape=s=>String(s??'').replace(/[&<>"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
  /* "UTC" (the factory default) and "UTC0" (tzdata's spelling) are the same zone. */
  const same=(a,b)=>(a==='UTC'?'UTC0':a)===(b==='UTC'?'UTC0':b);
  function posixFor(name){const row=table().find(r=>r[0]===name);return row?row[1]:''}
  /* The IANA name to show for a stored zone: the saved name when it still matches, else a name with the same rules, preferring the canonical zone
     (tzdata zone1970.tab: Europe/London, not Europe/Guernsey) and then the first in the list. Home Assistant only sends the POSIX rule. */
  /* Many canonical zones share one rule (CET-1CEST: Berlin, Paris, Madrid ... and Africa/Ceuta), and the first in the list is rarely the one people know:
     Home Assistant sent Central European Time and the page showed Africa/Ceuta. These names win for their rule, most populous first. */
  const PREFERRED=['Europe/Berlin','Europe/London','Europe/Athens','Europe/Lisbon','Europe/Moscow','Europe/Istanbul','America/New_York','America/Chicago','America/Denver','America/Los_Angeles','America/Anchorage','America/Halifax','America/Mexico_City','America/Sao_Paulo','America/Argentina/Buenos_Aires','America/Bogota','America/Phoenix','America/Panama','America/Puerto_Rico','America/Caracas','America/Nuuk','Australia/Sydney','Australia/Adelaide','Australia/Brisbane','Asia/Shanghai','Asia/Seoul','Asia/Jakarta','Asia/Bangkok','Asia/Singapore','Asia/Dubai','Asia/Dhaka','Asia/Tashkent','Asia/Yekaterinburg','Asia/Vladivostok','Pacific/Port_Moresby','Pacific/Fiji','Pacific/Tongatapu','Pacific/Tahiti','Africa/Lagos','Africa/Maputo','Africa/Algiers','Africa/Abidjan','Africa/Casablanca','Africa/Tripoli'];
  function nameFor(posix,name){if(name&&same(posixFor(name),posix))return name;const rows=table().filter(r=>same(r[1],posix)),canon=Array.isArray(window.LE_TIMEZONES_CANONICAL)?window.LE_TIMEZONES_CANONICAL:[],preferred=PREFERRED,row=(preferred.map(n=>rows.find(r=>r[0]===n)).find(Boolean))||rows.find(r=>canon.includes(r[0]))||rows[0];return row?row[0]:''}
  function browserName(){try{return Intl.DateTimeFormat().resolvedOptions().timeZone||''}catch(_){return ''}}
  function label(name){return name.replace(/_/g,' ')}
  /* <option>s grouped by region; an unknown stored zone stays selectable as itself. */
  function options(selected,posix){const groups=new Map();for(const [name] of table()){const region=name.includes('/')?name.split('/')[0]:'Other';if(!groups.has(region))groups.set(region,[]);groups.get(region).push(name)}
    let html='';if(!selected&&posix)html+=`<option value="" selected>Custom: ${escape(posix)}</option>`;
    for(const [region,names] of groups)html+=`<optgroup label="${escape(region)}">${names.map(n=>`<option value="${escape(n)}"${n===selected?' selected':''}>${escape(label(n.includes('/')?n.slice(region.length+1):n))}</option>`).join('')}</optgroup>`;
    return html}
  window.LETimezone={posixFor,nameFor,browserName,options,label,same};
})();
