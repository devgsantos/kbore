#include "nstv/i18n.hpp"

#include "nstv/platform.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace nstv {
namespace {

enum LanguageIndex : int { kPt = 0, kEn = 1, kEs = 2 };

struct Entry {
  const char *en;
  const char *pt;
  const char *es;
};

// English source text -> pt-BR, es-ES. Keep keys byte-identical to the strings passed to tr(),
// including leading/trailing spaces of fragments that are concatenated with values.
const Entry kEntries[] = {
  // Navigation, content types and common actions
  {"Back", "Voltar", "Volver"},
  {"Settings", "Configurações", "Ajustes"},
  {"Open", "Abrir", "Abrir"},
  {"Watch", "Assistir", "Ver"},
  {"Favorite", "Favorito", "Favorito"},
  {"Favorites", "Favoritos", "Favoritos"},
  {"All Favorites", "Todos os favoritos", "Todos los favoritos"},
  {"Home", "Início", "Inicio"},
  {"Favorite channels", "Canais favoritos", "Canales favoritos"},
  {"Favorite movies", "Filmes favoritos", "Películas favoritas"},
  {"Favorite series", "Séries favoritas", "Series favoritas"},
  {"Recently added movies", "Filmes adicionados recentemente", "Películas añadidas recientemente"},
  {"Recently added series", "Séries adicionadas recentemente", "Series añadidas recientemente"},
  {"See all", "Ver tudo", "Ver todo"},
  {"Your favorites show up here", "Seus favoritos aparecem aqui", "Tus favoritos aparecen aquí"},
  {"Press Y on a channel, movie or series to add it.", "Pressione Y em um canal, filme ou série para adicionar.",
   "Pulsa Y en un canal, película o serie para añadirlo."},
  {"Live TV", "TV ao vivo", "TV en vivo"},
  {"Movies", "Filmes", "Películas"},
  {"Movie", "Filme", "Película"},
  {"Series", "Séries", "Series"},
  {"Radio", "Rádio", "Radio"},
  {"Item", "Item", "Elemento"},
  {"Categories", "Categorias", "Categorías"},
  {"Channels", "Canais", "Canales"},
  {"CHANNELS", "CANAIS", "CANALES"},
  {"ITEMS", "ITENS", "ELEMENTOS"},
  {"Online", "Online", "En línea"},
  {"Switch playlist", "Trocar lista", "Cambiar lista"},
  {"Skip 10", "Pular 10", "Saltar 10"},
  {"Grid view", "Grade", "Cuadrícula"},
  {"List view", "Lista", "Lista"},
  {"Grid view enabled (X)", "Visualização em grade (X)", "Vista en cuadrícula (X)"},
  {"List view enabled (X)", "Visualização em lista (X)", "Vista en lista (X)"},
  {"Delete", "Excluir", "Eliminar"},
  {"Change", "Alterar", "Cambiar"},
  {"Change state", "Alterar estado", "Cambiar estado"},
  {"Type", "Tipo", "Tipo"},
  {"Use this list", "Usar esta lista", "Usar esta lista"},
  {"Active", "Ativa", "Activa"},
  {"Default", "Padrão", "Predeterminado"},
  {"Off", "Desligado", "Desactivado"},
  {"On", "Ligado", "Activado"},
  {"Dynamic streaming", "Stream dinâmico", "Streaming dinámico"},
  {"Dynamic streaming: ", "Stream dinâmico: ", "Streaming dinámico: "},
  {"Audio sync", "Sincronia de áudio", "Sincronización de audio"},
  {"Audio sync: ", "Sincronia de áudio: ", "Sincronización de audio: "},
  {" (applies to the next channel opened)", " (vale para o próximo canal aberto)", " (se aplica al próximo canal abierto)"},
  {"Speech after the lips: raise. Before the lips: lower. Y resets.", "Fala depois da boca: aumente. Antes da boca: diminua. Y zera.", "Habla después de los labios: sube. Antes de los labios: baja. Y lo reinicia."},
  {"Quality follows the connection while a channel plays.", "A qualidade acompanha a conexão durante o canal.", "La calidad sigue a la conexión durante el canal."},
  {"Opens the best quality the connection allows and keeps it.", "Abre a melhor qualidade que a conexão permite e a mantém.", "Abre la mejor calidad que permite la conexión y la mantiene."},
  {"Untitled", "Sem título", "Sin título"},
  {"Empty", "Vazio", "Vacío"},
  {"Failed", "Falhou", "Error"},
  {"Timeout", "Tempo esgotado", "Tiempo agotado"},
  {"Please wait", "Aguarde", "Espera"},
  {"Local", "Local", "Local"},
  {"Dashboard", "Início", "Inicio"},
  {"Player", "Player", "Reproductor"},

  // Dashboard
  {" items", " itens", " elementos"},
  {" channels", " canais", " canales"},
  {" of ", " de ", " de "},
  {"Folder - ", "Pasta - ", "Carpeta - "},
  {"Folder", "Pasta", "Carpeta"},
  {"Now - ", "Agora - ", "Ahora - "},
  {"No guide data", "Sem guia", "Sin guía"},
  {"Select a category", "Selecione uma categoria", "Selecciona una categoría"},
  {"Select a folder or item", "Selecione uma pasta ou item", "Selecciona una carpeta o elemento"},
  {"Press A to open it", "Pressione A para abrir", "Pulsa A para abrir"},
  {"Loading items", "Carregando itens", "Cargando elementos"},
  {"Loading details...", "Carregando detalhes...", "Cargando detalles..."},
  {"No description available.", "Sem descrição disponível.", "Sin descripción disponible."},
  {"No playlist yet", "Nenhuma lista ainda", "Aún no hay listas"},
  {"Press + to open Settings and add an M3U playlist or Xtream account.",
    "Pressione + para abrir as Configurações e adicionar uma lista M3U ou conta Xtream.",
    "Pulsa + para abrir Ajustes y añadir una lista M3U o una cuenta Xtream."},
  {"Press + to add an M3U or Xtream playlist", "Pressione + para adicionar uma lista M3U ou Xtream",
    "Pulsa + para añadir una lista M3U o Xtream"},
  {"No playlist loaded", "Nenhuma lista carregada", "No hay ninguna lista cargada"},
  {"No active playlist", "Nenhuma lista ativa", "No hay ninguna lista activa"},
  {"No favorites yet", "Nenhum favorito ainda", "Aún no hay favoritos"},
  {"No favorites yet. Select an item and press Y.", "Nenhum favorito ainda. Selecione um item e pressione Y.",
    "Aún no hay favoritos. Selecciona un elemento y pulsa Y."},
  {"No category selected", "Nenhuma categoria selecionada", "Ninguna categoría seleccionada"},
  {"No categories loaded for this type.", "Nenhuma categoria carregada para este tipo.",
    "No hay categorías cargadas para este tipo."},
  {"No categories in this stream type", "Nenhuma categoria neste tipo", "No hay categorías en este tipo"},
  {"Empty folder", "Pasta vazia", "Carpeta vacía"},
  {"Folder has no items", "A pasta não tem itens", "La carpeta no tiene elementos"},
  {"Folder cache is empty", "O cache da pasta está vazio", "La caché de la carpeta está vacía"},
  {"  No items", "  Nenhum item", "  Sin elementos"},
  {"Only playable items can be favorited", "Só itens reproduzíveis podem ser favoritados",
    "Solo se pueden marcar como favoritos los elementos reproducibles"},
  {"Added favorite: ", "Favorito adicionado: ", "Favorito añadido: "},
  {"Removed favorite: ", "Favorito removido: ", "Favorito eliminado: "},
  {"Loaded favorites", "Favoritos carregados", "Favoritos cargados"},
  {"Could not identify this item", "Não foi possível identificar este item", "No se pudo identificar este elemento"},
  {"This item has no playback URL", "Este item não tem URL de reprodução", "Este elemento no tiene URL de reproducción"},
  {"Selected result is not in the loaded node tree", "O resultado selecionado não está na lista carregada",
    "El resultado seleccionado no está en la lista cargada"},

  // Search
  {"Search", "Buscar", "Buscar"},
  {"All results", "Todos os resultados", "Todos los resultados"},
  {"Searching...", "Buscando...", "Buscando..."},
  {"Search failed", "Falha na busca", "Error en la búsqueda"},
  {"Type at least 2 characters", "Digite pelo menos 2 caracteres", "Escribe al menos 2 caracteres"},
  {"No results for ", "Nenhum resultado para ", "Sin resultados para "},
  {" results", " resultados", " resultados"},
  {"Search channels, movies and series", "Buscar canais, filmes e séries", "Buscar canales, películas y series"},
  {"Find channels, movies and series in this playlist.", "Encontre canais, filmes e séries desta lista.",
    "Encuentra canales, películas y series de esta lista."},
  {"Press A to type a search.", "Pressione A para digitar a busca.", "Pulsa A para escribir la búsqueda."},
  {"Press A to search again.", "Pressione A para buscar de novo.", "Pulsa A para buscar de nuevo."},
  {"Only playable items and series can be favorited", "Só itens reproduzíveis e séries podem ser favoritados",
    "Solo se pueden marcar como favoritos elementos reproducibles y series"},

  // EPG
  {"EPG unavailable", "Guia indisponível", "Guía no disponible"},
  {"EPG not loaded", "Guia não carregado", "Guía no cargada"},
  {"EPG unavailable for this channel", "Guia indisponível para este canal", "Guía no disponible para este canal"},
  {"EPG not applicable", "Guia não se aplica", "La guía no se aplica"},
  {"EPG is available only for live channels", "O guia só está disponível para canais ao vivo",
    "La guía solo está disponible para canales en vivo"},
  {"NOW ", "AGORA ", "AHORA "},
  {"\nNEXT ", "\nDEPOIS ", "\nDESPUÉS "},

  // Loading and playlist state
  {"Loading", "Carregando", "Cargando"},
  {"Loading ", "Carregando ", "Cargando "},
  {"Loading...", "Carregando...", "Cargando..."},
  {"LOADING", "CARREGANDO", "CARGANDO"},
  {"Preparing interface...", "Preparando a interface...", "Preparando la interfaz..."},
  {"Loading playlist...", "Carregando lista...", "Cargando lista..."},
  {"Loading cached manifest...", "Carregando lista do cache...", "Cargando lista desde la caché..."},
  {"Loaded cached manifest: ", "Lista carregada do cache: ", "Lista cargada desde la caché: "},
  {"Refreshing stale manifest cache...", "Atualizando cache antigo da lista...", "Actualizando caché antigua de la lista..."},
  {"Preparing manifest...", "Preparando lista...", "Preparando lista..."},
  {"Downloading manifest...", "Baixando lista...", "Descargando lista..."},
  {"Downloading manifest... ", "Baixando lista... ", "Descargando lista... "},
  {"Decompressing manifest... ", "Descompactando lista... ", "Descomprimiendo lista... "},
  {"Parsing manifest tree... ", "Organizando lista... ", "Organizando lista... "},
  {"Manifest ready: ", "Lista pronta: ", "Lista preparada: "},
  {"Saving manifest...", "Salvando lista...", "Guardando lista..."},
  {"Saving playlist cache... ", "Salvando cache da lista... ", "Guardando caché de la lista... "},
  {"Playlist cache saved", "Cache da lista salvo", "Caché de la lista guardada"},
  {"Playlist cache save failed", "Falha ao salvar o cache da lista", "Error al guardar la caché de la lista"},
  {"Playlist is already loading. Please wait.", "A lista já está carregando. Aguarde.", "La lista ya se está cargando. Espera."},
  {"Loaded ", "Carregados ", "Cargados "},
  {" channels loaded from ", " canais carregados de ", " canales cargados de "},
  {" channels loaded from API, page ", " canais carregados da API, página ", " canales cargados de la API, página "},
  {", page ", ", página ", ", página "},
  {"Loading channels from cache...", "Carregando canais do cache...", "Cargando canales desde la caché..."},
  {"Loading channels in background...", "Carregando canais em segundo plano...", "Cargando canales en segundo plano..."},
  {"Loading more channels from cache...", "Carregando mais canais do cache...", "Cargando más canales desde la caché..."},
  {"Loading more channels in background...", "Carregando mais canais em segundo plano...",
    "Cargando más canales en segundo plano..."},
  {"Loaded folder from cache", "Pasta carregada do cache", "Carpeta cargada desde la caché"},
  {"Loaded folder from API", "Pasta carregada da API", "Carpeta cargada desde la API"},
  {"Failed to load channels for this category.", "Falha ao carregar os canais desta categoria.",
    "Error al cargar los canales de esta categoría."},
  {"Failed to load more channels.", "Falha ao carregar mais canais.", "Error al cargar más canales."},
  {"Failed to load folder items.", "Falha ao carregar os itens da pasta.", "Error al cargar los elementos de la carpeta."},
  {"Failed to load stream data. Check the playlist info and add it again.",
    "Falha ao carregar os dados. Confira as informações da lista e adicione-a novamente.",
    "Error al cargar los datos. Revisa la información de la lista y vuelve a añadirla."},
  {"Parser returned an empty manifest", "O servidor retornou uma lista vazia", "El servidor devolvió una lista vacía"},
  {"Playlist URL/source is empty", "A URL da lista está vazia", "La URL de la lista está vacía"},
  {"Internal parser API base URL is empty", "A URL da API interna está vazia", "La URL de la API interna está vacía"},
  {"Internal parser API base URL is empty.", "A URL da API interna está vazia.", "La URL de la API interna está vacía."},
  {"Could not save config.json", "Não foi possível salvar o config.json", "No se pudo guardar config.json"},
  {"Could not connect to the server", "Não foi possível conectar ao servidor", "No se pudo conectar al servidor"},
  {"Server did not respond (timeout)", "O servidor não respondeu (tempo esgotado)", "El servidor no respondió (tiempo agotado)"},
  {"Access denied or stream not found", "Acesso negado ou conteúdo não encontrado", "Acceso denegado o contenido no encontrado"},
  {"timed out", "tempo esgotado", "tiempo agotado"},

  // Playlists
  {"Playlists", "Listas", "Listas"},
  {"Add Playlist", "Adicionar lista", "Añadir lista"},
  {"ADD LIST", "ADICIONAR LISTA", "AÑADIR LISTA"},
  {"Add M3U playlist", "Adicionar lista M3U", "Añadir lista M3U"},
  {"Add Xtream account", "Adicionar conta Xtream", "Añadir cuenta Xtream"},
  {"M3U playlist", "Lista M3U", "Lista M3U"},
  {"Xtream account", "Conta Xtream", "Cuenta Xtream"},
  {"Xtream API", "API Xtream", "API Xtream"},
  {"Choose the active list or add a new source.", "Escolha a lista ativa ou adicione uma nova fonte.",
    "Elige la lista activa o añade una nueva fuente."},
  {"Type or paste an M3U link with the Switch keyboard.", "Digite ou cole um link M3U com o teclado do Switch.",
    "Escribe o pega un enlace M3U con el teclado de la Switch."},
  {"Server, username and password from your provider.", "Servidor, usuário e senha do seu provedor.",
    "Servidor, usuario y contraseña de tu proveedor."},
  {"Playlist name", "Nome da lista", "Nombre de la lista"},
  {"Playlist name is required", "Informe o nome da lista", "El nombre de la lista es obligatorio"},
  {"M3U URL", "URL M3U", "URL M3U"},
  {"M3U URL is required", "Informe a URL M3U", "La URL M3U es obligatoria"},
  {"Optional EPG URL", "URL do guia (opcional)", "URL de la guía (opcional)"},
  {"Xtream server URL", "URL do servidor Xtream", "URL del servidor Xtream"},
  {"Xtream server URL is required", "Informe a URL do servidor Xtream", "La URL del servidor Xtream es obligatoria"},
  {"Xtream username", "Usuário Xtream", "Usuario Xtream"},
  {"Xtream username is required", "Informe o usuário Xtream", "El usuario Xtream es obligatorio"},
  {"Xtream password", "Senha Xtream", "Contraseña Xtream"},
  {"Xtream password is required", "Informe a senha Xtream", "La contraseña Xtream es obligatoria"},
  {"Press X again to delete this playlist.", "Pressione X de novo para excluir esta lista.",
    "Pulsa X de nuevo para eliminar esta lista."},
  {"Press X again to delete ", "Pressione X de novo para excluir ", "Pulsa X de nuevo para eliminar "},
  {"Playlist deleted: ", "Lista excluída: ", "Lista eliminada: "},
  {"Playlist deleted. Add a new list to continue.", "Lista excluída. Adicione uma nova lista para continuar.",
    "Lista eliminada. Añade una nueva lista para continuar."},
  {"Cached Playlist", "Lista em cache", "Lista en caché"},
  {"Local List", "Lista local", "Lista local"},
  {"Xtream List", "Lista Xtream", "Lista Xtream"},
  {"Playlist", "Lista", "Lista"},
  {"Uncategorized", "Sem categoria", "Sin categoría"},
  {"Channel", "Canal", "Canal"},
  {"Program", "Programa", "Programa"},

  // Settings
  {"Playback", "Reprodução", "Reproducción"},
  {"How the console behaves while a channel or movie is playing.",
    "Como o console se comporta enquanto um canal ou filme está tocando.",
    "Cómo se comporta la consola mientras se reproduce un canal o una película."},
  {"TV guide", "Guia de TV", "Guía de TV"},
  {"Programme times and how long guide data is kept.", "Horários da programação e por quanto tempo o guia fica salvo.",
    "Horarios de la programación y cuánto tiempo se guarda la guía."},
  {"Parental control", "Controle parental", "Control parental"},
  {"Parental Control", "Controle parental", "Control parental"},
  {"Hide categories or require a PIN to open them.", "Oculte categorias ou exija um PIN para abri-las.",
    "Oculta categorías o pide un PIN para abrirlas."},
  {"Hide categories or require the PIN to open them.", "Oculte categorias ou exija o PIN para abri-las.",
    "Oculta categorías o pide el PIN para abrirlas."},
  {"Updates", "Atualizações", "Actualizaciones"},
  {"How long playlists are served from cache before reloading.",
    "Por quanto tempo as listas vêm do cache antes de recarregar.",
    "Cuánto tiempo se usan las listas desde la caché antes de recargarlas."},
  {"Language", "Idioma", "Idioma"},
  {"Language used by the interface.", "Idioma usado na interface.", "Idioma de la interfaz."},
  {"Interface language", "Idioma da interface", "Idioma de la interfaz"},
  {"Follows the console language until you pick one.", "Segue o idioma do console até você escolher um.",
    "Sigue el idioma de la consola hasta que elijas uno."},
  {"Language: ", "Idioma: ", "Idioma: "},
  {"About", "Sobre", "Acerca de"},
  {"Time offset", "Ajuste de horário", "Ajuste de hora"},
  {"Per playlist. L/R changes by 1 hour.", "Por lista. L/R muda de 1 em 1 hora.", "Por lista. L/R cambia de 1 en 1 hora."},
  {"Guide refresh", "Atualização do guia", "Actualización de la guía"},
  {"Guide data stays cached for this long.", "Por quanto tempo o guia fica em cache.", "Cuánto tiempo se guarda la guía en caché."},
  {"Playlist refresh", "Atualização das listas", "Actualización de las listas"},
  {"Playlists load from cache until this interval expires.", "As listas vêm do cache até esse intervalo acabar.",
    "Las listas se cargan desde la caché hasta que acabe este intervalo."},
  {"Keep awake while playing", "Manter ativo durante a reprodução", "Mantener activa durante la reproducción"},
  {"Prevents the console from sleeping while something plays.", "Evita que o console entre em repouso enquanto algo toca.",
    "Evita que la consola entre en reposo mientras se reproduce algo."},
  {"Docked sleep timer", "Timer de desligamento na TV", "Temporizador de apagado en modo TV"},
  {"Stops playback after the chosen time. Any button resets it.",
    "Encerra a reprodução no tempo escolhido. Botões reiniciam.",
    "Detiene la reproducción al terminar. Un botón lo reinicia."},
  {"Battery warning", "Aviso de bateria", "Aviso de batería"},
  {"In handheld mode, warns before the console goes to sleep.", "No modo portátil, avisa antes de o console entrar em repouso.",
    "En modo portátil, avisa antes de que la consola entre en reposo."},
  {"Warning lead time", "Antecedência do aviso", "Antelación del aviso"},
  {"How long before sleep the warning appears.", "Quanto tempo antes do repouso o aviso aparece.",
    "Cuánto tiempo antes del reposo aparece el aviso."},
  {"Manage categories", "Gerenciar categorias", "Gestionar categorías"},
  {"Choose which categories are hidden or need the PIN.", "Escolha quais categorias ficam ocultas ou pedem o PIN.",
    "Elige qué categorías se ocultan o piden el PIN."},
  {"Change PIN", "Alterar PIN", "Cambiar PIN"},
  {"Always prevent", "Sempre evitar", "Evitar siempre"},
  {"Docked only", "Só na TV", "Solo en modo TV"},
  {"System default", "Padrão do sistema", "Predeterminado del sistema"},
  {"Cache only", "Só cache", "Solo caché"},
  {" minutes", " minutos", " minutos"},
  {" minute", " minuto", " minuto"},
  {" min", " min", " min"},
  {" hours", " horas", " horas"},
  {" hour", " hora", " hora"},
  {"1 hour", "1 hora", "1 hora"},
  {" seconds", " segundos", " segundos"},
  {"After ", "Após ", "Tras "},
  {" protected", " protegidas", " protegidas"},
  {"EPG offset: ", "Ajuste do guia: ", "Ajuste de la guía: "},
  {"Playback sleep: ", "Repouso na reprodução: ", "Reposo al reproducir: "},
  {"Docked sleep timer: ", "Timer na TV: ", "Temporizador en modo TV: "},
  {"Battery warning estimate: ", "Aviso de bateria: ", "Aviso de batería: "},
  {"Sleep warning lead: ", "Antecedência do aviso: ", "Antelación del aviso: "},
  {"Manifest refresh: ", "Atualização das listas: ", "Actualización de las listas: "},
  {"EPG refresh: ", "Atualização do guia: ", "Actualización de la guía: "},
  {"Config file: ", "Arquivo de configuração: ", "Archivo de configuración: "},
  {"Kbore is an IPTV and VOD player for user-provided playlists.",
    "O Kboré é um player de IPTV e VOD para listas fornecidas pelo usuário.",
    "Kboré es un reproductor de IPTV y VOD para listas proporcionadas por el usuario."},
  {"It does not provide playlists, channels, movies, series or servers.",
    "Ele não fornece listas, canais, filmes, séries nem servidores.",
    "No proporciona listas, canales, películas, series ni servidores."},
  {"Playlist URLs, credentials and playback sources are the user's responsibility.",
    "URLs de listas, credenciais e fontes de reprodução são responsabilidade do usuário.",
    "Las URL de las listas, las credenciales y las fuentes de reproducción son responsabilidad del usuario."},
  {"Built with devkitPro/libnx, FFmpeg, Deko3D, SDL, cURL and Tabler Icons.",
    "Feito com devkitPro/libnx, FFmpeg, Deko3D, SDL, cURL e Tabler Icons.",
    "Hecho con devkitPro/libnx, FFmpeg, Deko3D, SDL, cURL y Tabler Icons."},
  {"Developed by Gilson Santos", "Desenvolvido por Gilson Santos", "Desarrollado por Gilson Santos"},

  // Parental control
  {"Visible", "Visível", "Visible"},
  {"Hidden", "Oculta", "Oculta"},
  {"Hide", "Ocultar", "Ocultar"},
  {"Locked", "Bloqueada", "Bloqueada"},
  {"Lock", "Bloquear", "Bloquear"},
  {"Unlock", "Desbloquear", "Desbloquear"},
  {"left arrow", "seta esquerda", "flecha izquierda"},
  {"right arrow", "seta direita", "flecha derecha"},
  {"up arrow", "seta para cima", "flecha arriba"},
  {"down arrow", "seta para baixo", "flecha abajo"},
  {"A cycles: Visible -> Hidden -> Locked", "A alterna: Visível -> Oculta -> Bloqueada",
    "A alterna: Visible -> Oculta -> Bloqueada"},
  {"Press A to open parental controls", "Pressione A para abrir o controle parental",
    "Pulsa A para abrir el control parental"},
  {"Load a playlist first, then come back to protect its categories.",
    "Carregue uma lista primeiro e depois volte para proteger as categorias.",
    "Carga una lista primero y luego vuelve para proteger sus categorías."},
  {"Current parental PIN", "PIN parental atual", "PIN parental actual"},
  {"New numeric parental PIN", "Novo PIN parental numérico", "Nuevo PIN parental numérico"},
  {"PIN must have at least 4 numbers", "O PIN precisa ter pelo menos 4 números", "El PIN debe tener al menos 4 números"},
  {"Parental PIN changed", "PIN parental alterado", "PIN parental cambiado"},
  {"Parental PIN cancelled", "PIN parental cancelado", "PIN parental cancelado"},
  {"Parental PIN accepted", "PIN parental aceito", "PIN parental aceptado"},
  {"Wrong parental PIN", "PIN parental incorreto", "PIN parental incorrecto"},
  {" - wrong PIN", " - PIN incorreto", " - PIN incorrecto"},
  {"Parental PIN for ", "PIN parental de ", "PIN parental de "},
  {"You don't have permission to watch this content.", "Você não tem permissão para assistir a este conteúdo.",
    "No tienes permiso para ver este contenido."},

  // Player and streams
  {"Loading stream", "Carregando transmissão", "Cargando transmisión"},
  {"Connecting", "Conectando", "Conectando"},
  {"Retrying connection", "Tentando conectar de novo", "Reintentando la conexión"},
  {"No answer, retrying...  |  B: cancel", "Sem resposta, tentando de novo...  |  B: cancelar",
    "Sin respuesta, reintentando...  |  B: cancelar"},
  {"No answer yet, retrying (attempt ", "Sem resposta ainda, tentando de novo (tentativa ",
    "Aún sin respuesta, reintentando (intento "},
  {")  |  B: cancel", ")  |  B: cancelar", ")  |  B: cancelar"},
  {"B: cancel", "B: cancelar", "B: cancelar"},
  {"Failed to load stream", "Falha ao carregar a transmissão", "Error al cargar la transmisión"},
  {"Player backend not available", "Player indisponível", "Reproductor no disponible"},
  {"Playing: ", "Reproduzindo: ", "Reproduciendo: "},
  {"PLAYING", "REPRODUZINDO", "REPRODUCIENDO"},
  {"PLAYING AUDIO", "TOCANDO ÁUDIO", "REPRODUCIENDO AUDIO"},
  {"PAUSED", "PAUSADO", "EN PAUSA"},
  {"PAUSE", "PAUSAR", "PAUSA"},
  {"PLAY", "REPRODUZIR", "REPRODUCIR"},
  {"BACK", "VOLTAR", "VOLVER"},
  {"ERROR", "ERRO", "ERROR"},
  {"Playback stopped", "Reprodução parada", "Reproducción detenida"},
  {"Playback paused", "Reprodução pausada", "Reproducción en pausa"},
  {"Playback resumed", "Reprodução retomada", "Reproducción reanudada"},
  {"Playback position changed", "Posição alterada", "Posición cambiada"},
  {"Skipped -10", "Voltou 10", "Retrocedió 10"},
  {"Skipped +10", "Avançou 10", "Avanzó 10"},
  {"Rewind 10 seconds", "Voltar 10 segundos", "Retroceder 10 segundos"},
  {"Rewind 30 seconds", "Voltar 30 segundos", "Retroceder 30 segundos"},
  {"Forward 10 seconds", "Avançar 10 segundos", "Avanzar 10 segundos"},
  {"Forward 30 seconds", "Avançar 30 segundos", "Avanzar 30 segundos"},
  {"Touch BACK or press B to return", "Toque em VOLTAR ou pressione B para sair", "Toca VOLVER o pulsa B para salir"},
  {"SWIPE RIGHT FROM LEFT EDGE: EXIT | TAP CENTER: PAUSE",
    "DESLIZE DA BORDA ESQUERDA: SAIR | TOQUE NO CENTRO: PAUSAR",
    "DESLIZA DESDE EL BORDE IZQUIERDO: SALIR | TOCA EL CENTRO: PAUSA"},
  {"SWIPE RIGHT FROM LEFT EDGE: EXIT | -30 -10 PAUSE +10 +30 | DRAG TIMELINE",
    "DESLIZE DA BORDA ESQUERDA: SAIR | -30 -10 PAUSAR +10 +30 | ARRASTE A BARRA",
    "DESLIZA DESDE EL BORDE IZQUIERDO: SALIR | -30 -10 PAUSA +10 +30 | ARRASTRA LA BARRA"},
  {"Sleep timer reset", "Timer reiniciado", "Temporizador reiniciado"},
  {"Sleep timer ended", "Timer encerrado", "Temporizador terminado"},
  {"Sleep timer ending soon - Playback stops in ~", "O timer está acabando - A reprodução para em ~",
    "El temporizador está por terminar - La reproducción se detiene en ~"},
  {"Sleep timer ending soon\nPlayback stops in ~", "O timer está acabando\nA reprodução para em ~",
    "El temporizador está por terminar\nLa reproducción se detiene en ~"},
  {"Console may sleep soon - Auto sleep in ~", "O console pode entrar em repouso - Repouso em ~",
    "La consola puede entrar en reposo - Reposo en ~"},
  {"Console may sleep soon\nAuto sleep in ~", "O console pode entrar em repouso\nRepouso em ~",
    "La consola puede entrar en reposo\nReposo en ~"},
  {" - Press any button to keep watching", " - Pressione qualquer botão para continuar assistindo",
    " - Pulsa cualquier botón para seguir viendo"},
  {"\nPress any button to keep watching", "\nPressione qualquer botão para continuar assistindo",
    "\nPulsa cualquier botón para seguir viendo"},
  {"Press any button to keep watching    B BACK", "Pressione qualquer botão para continuar    B VOLTAR",
    "Pulsa cualquier botón para seguir    B VOLVER"},
};

using Table = std::unordered_map<std::string_view, const char *>;

const Table &table(int language) {
  static const Table pt = [] {
    Table t;
    for (const Entry &e : kEntries) t.emplace(e.en, e.pt);
    return t;
  }();
  static const Table es = [] {
    Table t;
    for (const Entry &e : kEntries) t.emplace(e.en, e.es);
    return t;
  }();
  return language == kEs ? es : pt;
}

std::atomic<int> g_language{kEn};

int languageIndex(const std::string &code) {
  if (code == "pt-BR") return kPt;
  if (code == "es-ES") return kEs;
  return kEn;
}

} // namespace

std::string normalizeUiLanguage(const std::string &code) {
  std::string lower;
  for (char c : code) lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c == '_' ? '-' : c))));
  if (lower.rfind("pt", 0) == 0) return "pt-BR";
  if (lower.rfind("es", 0) == 0) return "es-ES";
  if (lower.rfind("en", 0) == 0) return "en-US";
  return "";
}

std::string resolveUiLanguage(const std::string &configured) {
  const std::string chosen = normalizeUiLanguage(configured);
  if (!chosen.empty()) return chosen;
  const std::string system = normalizeUiLanguage(platformSystemLanguage());
  return system.empty() ? "en-US" : system;
}

void setUiLanguage(const std::string &code) {
  g_language.store(languageIndex(resolveUiLanguage(code)));
}

std::string uiLanguage() {
  switch (g_language.load()) {
    case kPt: return "pt-BR";
    case kEs: return "es-ES";
    default: return "en-US";
  }
}

std::string uiLanguageLabel(const std::string &code) {
  const std::string normalized = normalizeUiLanguage(code);
  if (normalized == "pt-BR") return "Português (Brasil)";
  if (normalized == "es-ES") return "Español (España)";
  if (normalized == "en-US") return "English (US)";
  return tr("System default");
}

std::string nextUiLanguage(const std::string &code, int direction) {
  static const std::vector<std::string> values{"pt-BR", "en-US", "es-ES"};
  const std::string current = resolveUiLanguage(code);
  auto it = std::find(values.begin(), values.end(), current);
  int index = it == values.end() ? 0 : static_cast<int>(std::distance(values.begin(), it));
  const int count = static_cast<int>(values.size());
  index = ((index + direction) % count + count) % count;
  return values[static_cast<std::size_t>(index)];
}

const char *tr(const char *english) {
  const int language = g_language.load();
  if (language == kEn || !english) return english;
  const Table &t = table(language);
  auto found = t.find(english);
  return found == t.end() ? english : found->second;
}

std::string tr(const std::string &english) {
  const int language = g_language.load();
  if (language == kEn) return english;
  const Table &t = table(language);
  auto found = t.find(english);
  return found == t.end() ? english : std::string(found->second);
}

} // namespace nstv
